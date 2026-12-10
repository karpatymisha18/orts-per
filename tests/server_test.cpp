// The openRTS server (docs/server.md): the login and its refusals, the
// snapshot, the relays by RTS's rules, junctions, couplings and cuts, pause
// and time, a reconnect, flooding; then over real TCP with openRTS's client;
// with an installation, Kuban's counts against rts_server.exe's and its
// signals and junctions from the console.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <mutex>
#include <thread>
#include <vector>

#include <openrts/formats/route_database.hpp>
#include <openrts/formats/track_database.hpp>
#include <openrts/formats/track_sections.hpp>
#include <openrts/net/datagram.hpp>
#include <openrts/net/connection.hpp>
#include <openrts/net/packages.hpp>
#include <openrts/net/placement.hpp>
#include <openrts/net/play.hpp>
#include <openrts/net/snapshot.hpp>
#include <openrts/net/voice.hpp>
#include <openrts/net/world.hpp>
#include <openrts/server/console.hpp>
#include <openrts/server/game_server.hpp>
#include <openrts/server/voice_recorder.hpp>
#include <openrts/server/server_route.hpp>
#include <openrts/server/session.hpp>
#include <openrts/server/station_routes.hpp>
#include <openrts/ui/text.hpp>
#include <openrts/server/transport.hpp>
#include <openrts/simulation/track_network.hpp>
#include <openrts/simulation/train.hpp>

namespace {

using namespace openrts;
using net::Package;
constexpr std::uint16_t P(const Package p) { return net::id(p); }

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

// ---- a synthetic track: end 10 - [1: 100 m] - junction 20; branch 0 -> [2] -> end 11; branch 1 -> [3] -> end 12.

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
    return "TrackNode ( " + std::to_string(index) + " TrVectorNode ( TrVectorSections ( 1 " + sections + ") ) TrPins ( 1 1 " + pins + ") )\n";
}

std::unique_ptr<simulation::TrackNetwork> switch_track() {
    const std::string nodes =
        vector_node(1, section(0, 0), pin(10, 1) + pin(20, 1)) +
        "TrackNode ( 20 TrJunctionNode ( 0 7 0 ) UiD ( 0 0 55 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 2 " + pin(1, 0) + pin(2, 1) + pin(3, 1) +
        ") )\n" + vector_node(2, section(0, 100), pin(20, 0) + pin(11, 1)) + vector_node(3, section(1.5, 100), pin(20, 0) + pin(12, 1)) +
        "TrackNode ( 10 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 " + pin(1, 1) + ") )\n" +
        "TrackNode ( 11 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 " + pin(2, 0) + ") )\n" +
        "TrackNode ( 12 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 " + pin(3, 0) + ") )\n";
    const std::string tdb = "SIMISA@@@@@@@@@@JINX0T0t______\nTrackDB ( Serial ( 1 ) TrackNodes ( 20\n" + nodes + ") TrItemTable ( 0\n) )\n";
    auto sections = formats::parse_track_sections(sections_text);
    auto db = formats::parse_track_database(tdb);
    check(sections.ok() && db.ok(), "synthetic track parses");
    return std::make_unique<simulation::TrackNetwork>(std::move(db), std::move(sections));
}

// ---- what the server sends, per connection.

struct Recorder final : server::Transport {
    std::map<server::ConnectionId, net::Bytes> out;
    std::set<server::ConnectionId> closed;
    void send(const server::ConnectionId to, net::Bytes bytes) override {
        auto& b = out[to];
        b.insert(b.end(), bytes.begin(), bytes.end());
    }
    void close(const server::ConnectionId to) override { closed.insert(to); }
};

struct Got {
    std::uint16_t id{};
    net::Bytes body;
};

// The packages sent to a connection since the last call.
std::vector<Got> take(Recorder& r, const server::ConnectionId c) {
    std::vector<Got> got;
    auto& bytes = r.out[c];
    const auto frames = net::split_frames(bytes);
    for (const auto& f : frames.frames) got.push_back({f.id, net::Bytes(f.body.begin(), f.body.end())});
    bytes.clear();
    return got;
}

std::vector<std::uint16_t> ids(const std::vector<Got>& got) {
    std::vector<std::uint16_t> out;
    for (const auto& g : got) out.push_back(g.id);
    return out;
}

bool has(const std::vector<Got>& got, const std::uint16_t id) {
    for (const auto& g : got) {
        if (g.id == id) return true;
    }
    return false;
}

struct Reply {
    std::uint16_t version{};
    std::u16string description;
    std::uint8_t season{}, weather{};
    std::u16string route;
    std::uint32_t counts[4]{};
};

std::u16string reply_text(net::WireReader& r) {
    const auto n = r.u16();
    std::u16string text;
    for (std::uint16_t i = 0; i < n; ++i) text.push_back(static_cast<char16_t>(r.u16()));
    r.u16();
    return text;
}

// The raw login reply at the front of a connection's bytes (no length field); consumed.
std::optional<Reply> take_reply(Recorder& rec, const server::ConnectionId c) {
    auto& bytes = rec.out[c];
    net::WireReader r(bytes);
    if (r.u16() != P(Package::login)) return std::nullopt;
    Reply reply;
    reply.version = r.u16();
    reply.description = reply_text(r);
    reply.season = r.u8();
    reply.weather = r.u8();
    reply.route = reply_text(r);
    for (auto& v : reply.counts) v = r.u32();
    if (!r.ok()) return std::nullopt;
    bytes.erase(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(r.position()));
    return reply;
}

net::Bytes login(const std::u16string& nick, const std::uint16_t version = 101) {
    net::WireWriter w;
    w.u16(version);
    w.u16(static_cast<std::uint16_t>(nick.size()));
    for (const auto c : nick) w.u16(static_cast<std::uint16_t>(c));
    w.u16(0);
    return w.take();
}

// openRTS's console login: the nick, then the dispatcher's password.
net::Bytes console_login(const std::u16string& nick, const std::u16string& password) {
    auto body = login(nick);
    net::WireWriter w;
    w.text_u16(password);
    const auto tail = w.take();
    body.insert(body.end(), tail.begin(), tail.end());
    return body;
}

formats::WagonDefinition car_definition() {
    formats::WagonDefinition car;
    car.length = 16.0f;
    car.width = 3.0f;
    car.height = 4.5f;
    car.mass = 50000.0f;
    return car;
}

server::NewTrain new_train(const formats::WagonDefinition& car, const std::uint32_t node, const double offset, const std::uint32_t number) {
    server::NewTrain t;
    for (std::uint32_t i = 0; i < 2; ++i) {
        t.cars.push_back({.definition = &car});
        net::TrainCar record;
        record.file = u"test\\car.wag";
        record.uid = (number << 18) | i;
        record.mass = car.mass;
        record.width = car.width;
        record.length = car.length;
        record.height = car.height;
        record.handbrake = 0.0f;
        record.max_handbrake = 0.0f;
        t.records.push_back(record);
    }
    t.node = node;
    t.offset = offset;
    t.forward = true;
    t.number = number;
    t.top_speed = 30.0f;
    return t;
}

net::Bytes player_pos() {
    net::PlayerPosition p;
    p.train = 1;
    p.tile_x = 0;
    p.tile_z = 0;
    p.x = 10.0f;
    p.z = 50.0f;
    return net::encode_player_pos(p);
}

void game() {
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    options.counts = {20, 0, 1, 2};
    {
        // Consoles are not taken by default (they come after the server).
        Recorder off;
        server::GameServer closed(off, options, *network, nullptr);
        closed.connected(1, "127.0.0.1:1");
        closed.received(1, P(Package::console_login), login(u"DSP"));
        check(off.out[1].size() == 2 && off.out[1][0] == 0x02 && off.closed.contains(1), "consoles off: a local console gets 0x4702");
    }
    options.consoles = true;
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    double now = 0.0;
    game.tick(now);

    // Refusals: a wrong version, a dispatcher console (not yet), not a login.
    game.connected(9, "127.0.0.1:9");
    game.received(9, P(Package::login), login(u"Old", 100));
    check(rec.out[9].size() == 2 && rec.out[9][0] == 0x05 && rec.out[9][1] == 0x47 && rec.closed.contains(9), "protocol 100: 0x4705 and closed");
    game.connected(10, "10.0.0.5:10");
    game.received(10, P(Package::console_login), login(u"DSP"));
    check(rec.out[10].size() == 2 && rec.out[10][0] == 0x02 && rec.closed.contains(10),
          "a console from elsewhere, the server without a dispatcher password: 0x4702");
    {
        // The dispatcher's password (2026-11-21): from elsewhere a console
        // needs it; from this computer none; a wrong one gets 0x4707.
        Recorder guarded_out;
        auto guarded_options = options;
        guarded_options.dispatcher_password = "пароль-7";
        server::GameServer guarded(guarded_out, guarded_options, *network, nullptr);
        guarded.connected(1, "10.0.0.5:1");
        guarded.received(1, P(Package::console_login), login(u"DSP"));
        check(guarded_out.out[1] == net::Bytes{0x07, 0x47} && guarded_out.closed.contains(1), "a console from elsewhere without the password: 0x4707");
        guarded.connected(2, "10.0.0.5:2");
        guarded.received(2, P(Package::console_login), console_login(u"DSP", u"пароль-8"));
        check(guarded_out.out[2] == net::Bytes{0x07, 0x47} && guarded_out.closed.contains(2), "a console from elsewhere, a wrong password: 0x4707");
        guarded.connected(3, "10.0.0.5:3");
        guarded.received(3, P(Package::console_login), console_login(u"DSP", u"пароль-7"));
        check(take_reply(guarded_out, 3).has_value() && !guarded_out.closed.contains(3), "a console from elsewhere with the password: logged in");
        guarded.connected(4, "127.0.0.1:4");
        guarded.received(4, P(Package::console_login), login(u"DSP2"));
        check(take_reply(guarded_out, 4).has_value() && !guarded_out.closed.contains(4), "a console from this computer: no password needed");
        guarded.connected(5, "10.0.0.6:5");
        guarded.received(5, P(Package::login), login(u"Bob"));
        check(take_reply(guarded_out, 5).has_value(), "a player needs no password");
    }
    {
        // Places (2026-11-21): a new player beyond them refused as when new
        // players are not taken, one coming back not, consoles not counted;
        // Discord's party told again when the players' number changes.
        Recorder full_out;
        auto full_options = options;
        full_options.max_players = 2;
        full_options.discord_join = true;
        full_options.public_address = "26.1.2.3:800";
        server::GameServer full(full_out, full_options, *network, nullptr);
        const auto discord_of = [&](const server::ConnectionId c) {
            std::optional<net::OpenrtsDiscord> last;
            for (const auto& g : take(full_out, c)) {
                if (g.id == P(Package::openrts_hello)) last = net::openrts_hello_discord(g.body);
            }
            return last;
        };
        full.connected(1, "10.0.0.1:1");
        full.received(1, P(Package::login), login(u"A"));
        check(take_reply(full_out, 1).has_value(), "places: the first player");
        full.received(1, P(Package::openrts_hello), net::encode_openrts_hello());
        const auto first = discord_of(1);
        check(first && first->address == u"26.1.2.3:800" && first->players == 1 && first->places == 2, "the hello's answer: 1 of 2 places");
        full.connected(2, "10.0.0.2:2");
        full.received(2, P(Package::login), login(u"B"));
        check(take_reply(full_out, 2).has_value(), "places: the second player");
        full.connected(3, "127.0.0.1:3");
        full.received(3, P(Package::console_login), login(u"DSP"));
        check(take_reply(full_out, 3).has_value(), "places: a console is not a player");
        full.tick(1.0);
        const auto second = discord_of(1);
        check(second && second->players == 2, "the party told again: 2 of 2");
        full.connected(4, "10.0.0.4:4");
        full.received(4, P(Package::login), login(u"C"));
        check(full_out.out[4] == net::Bytes{0x02, 0x47} && full_out.closed.contains(4), "all places taken: 0x4702");
        full.closed(2);
        full.connected(5, "10.0.0.2:5");
        full.received(5, P(Package::login), login(u"C"));
        check(take_reply(full_out, 5).has_value(), "a place freed: a new player in");
        full.connected(6, "10.0.0.2:6");
        full.received(6, P(Package::login), login(u"B"));
        check(take_reply(full_out, 6).has_value(), "one coming back under his nick: in though the places are taken");
    }
    game.connected(11, "127.0.0.1:11");
    game.received(11, P(Package::time), net::Bytes(4));
    check(rec.out[11].size() == 2 && rec.out[11][0] == 0x04 && rec.closed.contains(11), "not a login: 0x4704");

    // Alice logs in: the reply as rts_server.exe writes it.
    game.connected(1, "127.0.0.1:1");
    game.received(1, P(Package::login), login(u"Alice"));
    const auto reply = take_reply(rec, 1);
    check(reply && reply->version == 101 && reply->route == u"testroute" && reply->season == 1 && reply->weather == 0,
          "the login reply: version, route, season, weather");
    check(server::parse_weather("storm") == 3 && server::parse_weather("rain") == 2 && !server::parse_weather("hail"), "weather names");
    check(net::openrts_hello_storm(net::encode_openrts_hello(net::openrts_features, true)) &&
              !net::openrts_hello_storm(net::encode_openrts_hello()) && net::decode_openrts_hello(net::encode_openrts_hello(1, true)) == 1,
          "the hello's thunderstorm byte");
    {
        const net::OpenrtsDiscord join{.address = u"26.1.2.3:800", .players = 3, .places = 16};
        check(!net::openrts_hello_discord(net::encode_openrts_hello(1, true)) &&
                  net::openrts_hello_discord(net::encode_openrts_hello(1, false, join)) == join &&
                  net::openrts_hello_discord(net::encode_openrts_hello(1, true, net::OpenrtsDiscord{})) == net::OpenrtsDiscord{} &&
                  net::openrts_hello_storm(net::encode_openrts_hello(1, true, join)),
              "the hello's Discord join (address, players, places) after the storm byte");
    }
    check(reply && reply->counts[0] == 20 && reply->counts[1] == 0 && reply->counts[2] == 1 && reply->counts[3] == 2, "the route's four counts");
    check(reply && reply->description == u"Маршрут: TestRoute\r\nСезон: Лето", "the description");
    check(!rec.closed.contains(1), "Alice stays connected");

    // No train yet: no world.
    // (rts_server.exe answers with the code alone, no length field.)
    game.received(1, P(Package::snapshot), {});
    check(rec.out[1] == net::Bytes{0x03, 0x47}, "no train: 0x4703");
    rec.out[1].clear();

    // A train for Alice: placed, assigned; the world.
    const auto a = game.add_train(new_train(car, 1, 45.0, 101), error);
    check(a == 1u, "train 1 placed: " + error);
    check(!game.add_train(new_train(car, 1, 50.0, 199), error) && error.rfind("occupied by train 1", 0) == 0,
          "not put where train 1 stands: " + error);
    check(game.assign(1, "Alice", error), "train 1 assigned: " + error);
    auto got = take(rec, 1);
    check(got.size() == 1 && got[0].id == P(Package::train_assign) && got[0].body.size() == 13 && got[0].body[4] == 1, "Alice: 0x4601 mine");
    game.received(1, P(Package::snapshot), {});
    {
        const auto bytes = rec.out[1];
        rec.out[1].clear();
        const auto read = net::read_snapshot(bytes);
        check(read.ok() && read.snapshot.root && read.snapshot.complete, "the snapshot reads whole");
        check(read.snapshot.trains.size() == 1 && read.snapshot.trains[0].mine() && read.snapshot.trains[0].pos && read.snapshot.trains[0].stands,
              "the snapshot: Alice's standing train");
        check(read.snapshot.junctions.size() == 1 && read.snapshot.junctions[0].index == 19, "the snapshot: junction index 19 (node 20)");
        check(read.snapshot.time && std::abs(*read.snapshot.time - 12.0f * 3600.0f) < 1.0f, "the snapshot: the time");
    }
    game.received(1, P(Package::snapshot), {});
    check(rec.out[1] == net::Bytes{0x03, 0x47}, "a second request: 0x4703");
    rec.out[1].clear();

    // Bob, and a train for him: Alice (playing) sees it come.
    game.connected(2, "127.0.0.1:2");
    game.received(2, P(Package::login), login(u"Bob"));
    check(take_reply(rec, 2).has_value(), "Bob's reply");
    const auto b = game.add_train(new_train(car, 2, 60.0, 102), error);
    check(b == 2u, "train 2 placed");
    got = take(rec, 1);
    check(has(got, P(Package::train_add)) && has(got, P(Package::train_pos)) && has(got, P(Package::train_stands)), "Alice sees train 2 come");
    check(take(rec, 2).empty(), "Bob in the menu gets no world yet");
    check(game.assign(2, "Bob", error), "train 2 to Bob");
    check(ids(take(rec, 2)) == std::vector<std::uint16_t>{P(Package::train_assign)}, "Bob: 0x4601");
    check(ids(take(rec, 1)) == std::vector<std::uint16_t>{P(Package::train_info)}, "Alice: train 2 is a player's now (0x4605)");
    game.received(2, P(Package::snapshot), {});
    {
        const auto bytes = rec.out[2];
        rec.out[2].clear();
        const auto read = net::read_snapshot(bytes);
        check(read.ok() && read.snapshot.trains.size() == 2, "Bob's snapshot: two trains");
        bool mine = false, other = false;
        for (const auto& t : read.snapshot.trains) {
            mine = mine || (t.id == 2 && t.mine());
            other = other || (t.id == 1 && !t.assign && t.kind == 1);
        }
        check(mine && other, "Bob's own train assigned, Alice's a player's");
    }

    // The train form (2026-11-21): its number to everyone (0x4605, not
    // another train's), its name and notes (0x461A) to everyone and in the
    // snapshot; a console's 0x461A takes them, a player's does not.
    {
        check(!game.set_number(2, 101, error) && error.find("train 1") != std::string::npos, "number 101 is train 1's: " + error);
        check(game.set_number(2, 2501, error), "train 2 is №2501: " + error);
        got = take(rec, 1);
        check(got.size() == 1 && got[0].id == P(Package::train_info) && net::decode_train_info(got[0].body)->number == 2501,
              "Alice gets 0x4605 with №2501");
        check(ids(take(rec, 2)) == std::vector<std::uint16_t>{P(Package::train_info)}, "Bob too");
        check(game.set_names(2, u"Пригородный", u"на Тимашевскую\r\nс остановками", error), "train 2's name and notes: " + error);
        got = take(rec, 1);
        check(got.size() == 1 && got[0].id == P(Package::train_names), "Alice gets 0x461A");
        take(rec, 2);
        check(game.names(2).first == u"Пригородный" && game.names(2).second == u"на Тимашевскую\r\nс остановками", "the server keeps them");
        game.connected(5, "127.0.0.1:5");
        game.received(5, P(Package::console_login), login(u"DSP5")); // a console gets the world without a train
        take_reply(rec, 5);
        game.received(5, P(Package::snapshot), {});
        const auto read = net::read_snapshot(rec.out[5]);
        rec.out[5].clear();
        bool named = false;
        for (const auto& t : read.snapshot.trains) named = named || (t.id == 2 && t.names && (*t.names)[0] == u"Пригородный");
        check(read.ok() && named, "a new player's snapshot carries the name");
        // The weather while the game runs (openrts_weather): to the consoles
        // and openRTS players, not to RTS's.
        take(rec, 5);
        take(rec, 1);
        auto weather = game.weather();
        weather.dynamic = 1;
        weather.seed = 77;
        weather.clock = 120.0;
        game.set_weather(weather);
        const auto to_console = take(rec, 5);
        std::optional<net::OpenrtsWeather> got_weather;
        for (const auto& g : to_console)
            if (g.id == P(Package::openrts_weather)) got_weather = net::decode_openrts_weather(g.body);
        check(got_weather && got_weather->dynamic == 1 && got_weather->seed == 77 && got_weather->clock == 120.0, "the console gets the dynamic weather");
        bool to_rts = false;
        for (const auto& g : take(rec, 1)) to_rts = to_rts || g.id == P(Package::openrts_weather);
        check(!to_rts, "an RTS player does not");
        weather.dynamic = 0;
        weather.weather = 3;
        game.set_weather(weather);
        check(game.weather().weather == 3 && !game.weather().dynamic, "a thunderstorm that stands");
        rec.out[5].clear();
        game.closed(5);
        net::WireWriter w;
        w.u32(2);
        w.text_u32(u"чужое");
        w.text_u32(u"");
        game.received(1, P(Package::train_names), w.data());
        check(game.names(2).first == u"Пригородный", "a player's 0x461A is not taken");
        take(rec, 1);
        take(rec, 2);
    }

    // Positions: relayed to the others only.
    {
        net::TrainPos pos;
        pos.node = 1;
        pos.offset = 18.0f;
        pos.direction = 0;
        pos.speed = 2.0f;
        pos.cars = {{24.0, 2.0f, 0.0f}, {8.0, 2.0f, 0.0f}};
        game.received(1, P(Package::train_pos), net::encode_train_pos(1, pos));
        got = take(rec, 2);
        check(got.size() == 1 && got[0].id == P(Package::train_pos), "Bob gets Alice's train_pos");
        check(take(rec, 1).empty(), "Alice does not get her own back");
        const auto trains = game.trains();
        check(!trains.empty() && std::abs(trains[0].speed - 2.0f) < 1e-3f && !trains[0].stands, "the server keeps the place and the speed");
        // A train_pos with a wrong car count is dropped.
        pos.cars.pop_back();
        game.received(1, P(Package::train_pos), net::encode_train_pos(1, pos));
        check(take(rec, 2).empty(), "a car count that does not match: dropped");
    }

    // player_pos: with the sender's id in front and its name after (84 bytes in play).
    game.received(1, P(Package::player_pos), player_pos());
    got = take(rec, 2);
    check(got.size() == 1 && got[0].id == P(Package::player_pos) && got[0].body.size() == 128 && got[0].body[0] == 1 && got[0].body[44] == 'A',
          "Bob gets Alice's place: her id, her name");

    // A car's light: to the players near the train (Bob has no place yet: he gets it).
    {
        net::CarLightState light{.train = 1, .car = 0, .light = 2, .lit = true};
        game.received(1, P(Package::car_light), net::encode_car_light(light));
        check(ids(take(rec, 2)) == std::vector<std::uint16_t>{P(Package::car_light)}, "Bob gets Alice's car light");
        light.train = 99;
        game.received(1, P(Package::car_light), net::encode_car_light(light));
        check(take(rec, 2).empty(), "a light of no known train goes nowhere");
    }

    // Junctions: a player's request, then the dispatcher's lock.
    {
        net::WireWriter w;
        w.u32(19);
        w.u32(1);
        w.u8(0);
        game.received(2, P(Package::junction), w.data());
        got = take(rec, 1);
        check(got.size() == 1 && got[0].id == P(Package::junction) && got[0].body[4] == 1, "Bob throws junction 20: Alice gets branch 1");
        check(network->junction(20)->selected == 1, "the server's junction is thrown");
        take(rec, 2);
        check(game.set_junction(20, 0, true, error), "the dispatcher locks it at branch 0: " + error);
        check(has(take(rec, 1), P(Package::junction)) && has(take(rec, 2), P(Package::junction)), "both get the locked junction");
        game.received(2, P(Package::junction), w.data());
        got = take(rec, 2);
        check(got.size() == 1 && got[0].body[4] == 0 && got[0].body[8] == 1, "a locked junction refused: Bob gets its state back");
        check(take(rec, 1).empty(), "and Alice gets nothing");
        check(game.set_junction(20, std::nullopt, false, error), "unlocked");
        take(rec, 1);
        take(rec, 2);
        // A hand switch thrown on foot: 0x4642, the junction and the branch.
        net::WireWriter hand;
        hand.u32(19);
        hand.u32(1);
        game.received(2, P(Package::junction_request), hand.data());
        got = take(rec, 1);
        check(got.size() == 1 && got[0].id == P(Package::junction) && got[0].body[4] == 1, "Bob's hand switch (0x4642): Alice gets branch 1");
        check(network->junction(20)->selected == 1, "the hand switch is thrown on the server");
        take(rec, 2);
    }

    // Asked for a train's look: to its owner alone.
    game.received(2, P(Package::state_request), net::encode_state_request(2, 1));
    check(ids(take(rec, 1)) == std::vector<std::uint16_t>{P(Package::state_request)}, "Alice is asked for her train's look");

    // Coupling: Alice's train 1 runs into Bob's train 2 (her front, his rear).
    game.received(1, P(Package::couple), net::encode_couple({.a = 1, .b = 2, .end_a = 1, .end_b = 0}));
    got = take(rec, 2);
    check(ids(got) == std::vector<std::uint16_t>{P(Package::train_assign), P(Package::couple), P(Package::train_id), P(Package::train_pos)},
          "Bob: not yours, the coupling, the id change, the merged place (in that order)");
    check(!got.empty() && got[0].body[4] == 0, "Bob's 0x4601 says not his");
    check(take(rec, 1).empty(), "Alice gets nothing back");
    {
        const auto trains = game.trains();
        check(trains.size() == 1 && trains[0].id == 1 && trains[0].cars == 4 && trains[0].owner == "Alice", "one train of four cars, Alice's");
    }
    game.received(1, P(Package::couple), net::encode_couple({.a = 1, .b = 2, .end_a = 1, .end_b = 0}));
    check(take(rec, 2).empty(), "a second coupling of a train gone: nothing");

    // Cutting: the part keeps the owner; its sender gets the server's id.
    game.received(1, P(Package::uncouple), net::encode_uncouple({.train = 1, .car = 2, .part = 100244, .side = 0}));
    got = take(rec, 1);
    check(got.size() == 1 && got[0].id == P(Package::train_id), "Alice: her part's id from the server");
    if (const auto change = got.empty() ? std::nullopt : net::decode_train_id_change(got[0].body)) {
        check(change->first == 100244 && change->second == 2, "local 100244 -> 2");
    }
    got = take(rec, 2);
    check(ids(got) == std::vector<std::uint16_t>{P(Package::uncouple), P(Package::train_pos), P(Package::train_pos)},
          "Bob: the cut with the new id, both parts' places");
    {
        const auto trains = game.trains();
        check(trains.size() == 2 && trains[0].cars == 2 && trains[1].cars == 2 && trains[1].owner == "Alice", "two trains of two cars, both Alice's");
    }

    // The server's own cut and coupling (the dispatcher's, as rts_server.exe
    // couples a LOOSE train run into another, 0x4501E0): to everyone, the
    // owner too, who must do the same with the train or its positions are
    // dropped (the car count).
    {
        check(game.cut(1, 1, error), "the server cuts train 1 before car 1: " + error);
        got = take(rec, 1);
        check(ids(got) == std::vector<std::uint16_t>{P(Package::uncouple), P(Package::train_pos), P(Package::train_pos)},
              "Alice, the owner, gets the server's cut");
        const auto cut = got.empty() ? std::nullopt : net::decode_uncouple(got[0].body);
        check(cut && cut->train == 1 && cut->car == 1 && cut->side == 0 && cut->part != 0, "the cut names her train and the part");
        check(ids(take(rec, 2)) == std::vector<std::uint16_t>{P(Package::uncouple), P(Package::train_pos), P(Package::train_pos)}, "Bob gets it too");
        const auto part = cut ? cut->part : 0u;
        check(game.trains().size() == 3, "three trains");
        check(game.couple(1, part, error), "the server joins them again: " + error);
        got = take(rec, 1);
        check(ids(got) == std::vector<std::uint16_t>{P(Package::couple), P(Package::train_pos)}, "Alice, the owner of A, gets the server's coupling");
        const auto c = got.empty() ? std::nullopt : net::decode_couple(got[0].body);
        check(c && c->a == 1 && c->b == part, "the coupling names her train and the part");
        take(rec, 2);
        const auto trains = game.trains();
        check(trains.size() == 2 && trains[0].cars == 2, "two trains of two cars again");
        check(!game.couple(1, 1, error) && !game.cut(1, 0, error), "no coupling with itself, no cut before car 0");
    }

    // Pause: announced, then nothing goes out; time every 300 s.
    game.set_paused(true);
    check(ids(take(rec, 1)) == std::vector<std::uint16_t>{P(Package::pause)} && ids(take(rec, 2)) == std::vector<std::uint16_t>{P(Package::pause)},
          "pause to both");
    now = 400.0;
    game.tick(now);
    check(take(rec, 1).empty(), "nothing while paused");
    game.set_paused(false);
    take(rec, 1);
    take(rec, 2);
    game.tick(now += 1.0);
    game.tick(now += 301.0);
    check(has(take(rec, 1), P(Package::time)), "the time every 300 s");
    take(rec, 2);

    // A message to Bob alone.
    check(game.message("Bob", u"Привет", error), "message sent");
    got = take(rec, 2);
    check(got.size() == 1 && got[0].id == P(Package::message), "Bob gets 0x4611");
    if (!got.empty()) {
        net::WireReader r(got[0].body);
        check(r.text_u32() == u"Привет", "with its text");
    }
    check(take(rec, 1).empty(), "Alice does not");

    // Alice leaves and comes back: her trains again, then the world.
    game.closed(1);
    take(rec, 2);
    game.connected(3, "127.0.0.1:3");
    game.received(3, P(Package::login), login(u"Alice"));
    check(take_reply(rec, 3).has_value(), "Alice again");
    got = take(rec, 3);
    check(got.size() == 2 && got[0].id == P(Package::train_assign) && got[1].id == P(Package::train_assign), "her two trains assigned again");
    game.received(3, P(Package::snapshot), {});
    check(net::read_snapshot(rec.out[3]).snapshot.trains.size() == 2, "and the world");
    rec.out[3].clear();

    // The same name while connected: the new connection takes over.
    game.connected(4, "127.0.0.1:4");
    game.received(4, P(Package::login), login(u"Alice"));
    check(rec.closed.contains(3) && take_reply(rec, 4).has_value(), "a second login of Alice closes the first");

    // Flooding.
    game.connected(5, "127.0.0.1:5");
    game.received(5, P(Package::login), login(u"Flood"));
    take_reply(rec, 5);
    for (int i = 0; i < 6000 && !rec.closed.contains(5); ++i) game.received(5, P(Package::object_state), net::Bytes(24));
    check(rec.closed.contains(5) && rec.out[5].size() >= 2 && rec.out[5][0] == 0x06 && rec.out[5][1] == 0x47, "a flood: 0x4706 and dropped");

    // The dispatcher's console: from this computer, the world with no train,
    // its commands and the game's state.
    game.set_console_commands([](const std::string_view line) { return "ran: " + std::string(line); });
    game.connected(6, "127.0.0.1:6");
    game.received(6, P(Package::console_login), login(u"DSP"));
    check(take_reply(rec, 6).has_value() && !rec.closed.contains(6), "a local console logs in");
    game.received(6, P(Package::snapshot), {});
    check(net::read_snapshot(rec.out[6]).snapshot.trains.size() == 2, "it gets the world with no train of its own");
    rec.out[6].clear();
    {
        net::WireWriter w;
        w.text_u32(u"trains");
        game.received(6, P(Package::console_command), w.data());
        got = take(rec, 6);
        check(got.size() == 1 && got[0].id == P(Package::console_reply), "a command answered");
        if (!got.empty()) {
            net::WireReader r(got[0].body);
            check(r.text_u32() == u"ran: trains", "with what it printed");
        }
        // From a player it is nothing.
        take(rec, 4);
        game.received(4, P(Package::console_command), w.data());
        check(take(rec, 4).empty(), "a player's command is dropped");
        game.tick(now += 1.5);
        got = take(rec, 6);
        bool state = false;
        for (const auto& g : got) {
            if (g.id != P(Package::console_state)) continue;
            const auto s = net::decode_console_state(g.body);
            state = s && s->trains.size() == 2 && s->users.size() >= 3;
            if (s) {
                for (const auto& t : s->trains) state = state && t.owner != 0; // both Alice's
            }
        }
        check(state, "the console gets the game's state: the trains with their owner");
        // What a train can take next, asked by the console (no station
        // routes on this track: not found).
        game.received(6, P(Package::console_next), net::encode_console_next_ask({.train = 1}));
        bool answered = false;
        for (const auto& g : take(rec, 6)) {
            if (g.id != P(Package::console_next_reply)) continue;
            const auto n = net::decode_console_next(g.body);
            answered = n && n->train == 1 && !n->found && n->routes.empty();
        }
        check(answered, "a console's console_next answered");
        // A route set on the console's map (console_route): a preview with
        // no end is answered, not set.
        game.received(6, P(Package::console_route), net::encode_console_route_ask({.kind = net::ConsoleRouteAsk::Kind::preview, .train = 1}));
        bool route_answered = false;
        for (const auto& g : take(rec, 6)) {
            if (g.id != P(Package::console_route_reply)) continue;
            const auto a = net::decode_console_route_answer(g.body);
            route_answered = a && a->train == 1 && a->kind == net::ConsoleRouteAsk::Kind::preview && !a->ok && a->spans.empty();
        }
        check(route_answered, "a console's console_route answered");
        {
            net::ConsoleRouteAsk ask{.kind = net::ConsoleRouteAsk::Kind::set, .train = 4, .rear_first = true, .shunting = true};
            ask.end = net::ConsoleRouteSpot{12, 34.5};
            ask.via.push_back({7, 1.25});
            ask.branches.emplace_back(99, 1);
            const auto m = net::decode_console_route_ask(net::encode_console_route_ask(ask));
            check(m && m->kind == net::ConsoleRouteAsk::Kind::set && m->train == 4 && m->rear_first && m->shunting && m->end && m->end->node == 12 &&
                      m->end->offset == 34.5 && m->via.size() == 1 && m->via[0].offset == 1.25 && m->branches.size() == 1 && m->branches[0].second == 1,
                  "console_route's ask both ways");
            net::ConsoleRouteAnswer answer{.kind = net::ConsoleRouteAsk::Kind::fetch, .train = 4, .ok = true, .message = u"маршрут", .junctions = 2};
            answer.spans.push_back({.node = 5, .forward = false, .from = 30.0, .to = 2.0});
            answer.request = ask;
            const auto b = net::decode_console_route_answer(net::encode_console_route_answer(answer));
            check(b && b->ok && b->kind == net::ConsoleRouteAsk::Kind::fetch && b->message == u"маршрут" && b->junctions == 2 && b->spans.size() == 1 &&
                      !b->spans[0].forward && b->spans[0].from == 30.0 && b->request && b->request->end && b->request->end->node == 12,
                  "console_route's answer both ways");
        }
        {
            // The segments after the trains (2026-11-21); a state without them still reads.
            net::ConsoleState s;
            s.trains.push_back({.id = 3, .number = 101});
            s.segments.push_back({.id = 7, .train = 3, .route = 552, .station = u"Краснодар-1", .name = u"НМ4БП => Н1", .reverse = true,
                                  .hold = true, .priority = 2, .state = 1, .thrown = 4, .junctions = 10});
            const auto back = net::decode_console_state(net::encode_console_state(s));
            check(back && back->segments.size() == 1 && back->segments[0].name == u"НМ4БП => Н1" && back->segments[0].reverse &&
                      back->segments[0].hold && !back->segments[0].reversed && back->segments[0].priority == 2 && back->segments[0].thrown == 4 &&
                      back->segments[0].junctions == 10,
                  "console_state: the segments both ways");
            net::ConsoleState without;
            without.trains = s.trains;
            auto old = net::encode_console_state(without);
            old.resize(old.size() - 4); // no segment count: a server before
            const auto read = net::decode_console_state(old);
            check(read && read->trains.size() == 1 && read->segments.empty(), "console_state without segments (an older server)");
            // A car's whole view (openrts_car_view, 2026-11-29): an ЭД9М's 275
            // lights (its destination board's sprites) in 35 bytes, the ones
            // out as well as the ones on, and its sound's streams.
            net::OpenrtsCarView view{.train = 7, .car = 3, .whole = true};
            for (std::size_t k = 0; k < 275; ++k) view.lights.push_back(k % 3 == 0 ? 1 : 0);
            view.streams = {0, 2, 0, 1, 65535};
            const auto view_bytes = net::encode_openrts_car_view(view);
            const auto view_back = net::decode_openrts_car_view(view_bytes);
            check(view_back && view_back->train == 7 && view_back->car == 3 && view_back->whole && view_back->lights == view.lights &&
                      view_back->streams == view.streams && view_bytes.size() == 4 + 4 + 1 + 2 + 35 + 2 + 2 * 5,
                  "openrts_car_view both ways: every light, on and off, and the streams");
            auto longer = view_bytes;
            longer.push_back(9); // a later field
            check(net::decode_openrts_car_view(longer).has_value(), "openrts_car_view with a later field still reads");
            // A cab's doors and, since 0.53.1, its windows (0x45FD); an older
            // openRTS's package ends after the doors.
            {
                const net::OpenrtsCabDoors cab{.train = 4, .car = 2, .open = {1, 0, 1}, .windows = {0, 1}};
                const auto bytes = net::encode_openrts_cab_doors(cab);
                const auto back = net::decode_openrts_cab_doors(bytes);
                check(back && back->open == cab.open && back->has_windows && back->windows == cab.windows,
                      "openrts_cab_doors both ways with the windows");
                auto older = bytes;
                older.resize(older.size() - 4 - 2);
                const auto old_back = net::decode_openrts_cab_doors(older);
                check(old_back && old_back->open == cab.open && !old_back->has_windows && old_back->windows.empty(),
                      "openrts_cab_doors from an older openRTS: the doors, no windows");
            }
            // A car's view with its brake pipe's ends (0.53.1); an older
            // owner's without them.
            {
                net::OpenrtsCarView ends_view{.train = 7, .car = 1, .whole = true, .lights = {1, 0}, .pipe_ends = std::uint8_t{0x42}};
                const auto with = net::decode_openrts_car_view(net::encode_openrts_car_view(ends_view));
                check(with && with->pipe_ends && *with->pipe_ends == 0x42 && with->lights == ends_view.lights,
                      "openrts_car_view with the pipe's ends");
                ends_view.pipe_ends.reset();
                const auto without = net::decode_openrts_car_view(net::encode_openrts_car_view(ends_view));
                check(without && !without->pipe_ends, "openrts_car_view of an older owner: no pipe ends");
            }
            // The engineer's cars for his helpers' F5 (0x45E5).
            {
                net::OpenrtsHelperCars cars{.train = 3, .driven = 0, .equalising = 5.15f};
                cars.cars.push_back({.pipe_ends = 0x41, .chocks = 1, .valves = 2, .handbrake = 40, .pipe = 4.87f, .auxiliary = 4.9f,
                                     .control = 4.95f, .cylinder = 1.234f, .independent = 3.8f, .main_reservoir = 8.5f, .force = -125300.0f,
                                     .brake_force = 64000.0f, .joint = -230400.0f});
                cars.cars.push_back({.pipe = 4.8f});
                const auto back = net::decode_openrts_helper_cars(net::encode_openrts_helper_cars(cars));
                const auto near = [](const float a, const float b, const float e) { return std::abs(a - b) <= e; };
                check(back && back->train == 3 && back->driven == 0 && near(back->equalising, 5.15f, 0.001f) && back->cars.size() == 2 &&
                          back->cars[0].pipe_ends == 0x41 && back->cars[0].chocks == 1 && back->cars[0].valves == 2 &&
                          back->cars[0].handbrake == 40 && near(back->cars[0].cylinder, 1.234f, 0.001f) &&
                          near(back->cars[0].independent, 3.8f, 0.001f) && near(back->cars[0].force, -125300.0f, 50.0f) &&
                          near(back->cars[0].brake_force, 64000.0f, 50.0f) && near(back->cars[0].joint, -230400.0f, 50.0f) &&
                          near(back->cars[1].pipe, 4.8f, 0.001f),
                      "openrts_helper_cars both ways");
                net::OpenrtsHelperCars none{.train = 3};
                const auto none_back = net::decode_openrts_helper_cars(net::encode_openrts_helper_cars(none));
                check(none_back && none_back->driven == 0xFFFFFFFFu && none_back->equalising < 0.0f, "openrts_helper_cars without a driven car");
            }
            check(!net::decode_openrts_car_view(net::ByteView(view_bytes.data(), 12)).has_value(), "a cut openrts_car_view does not read");
            // Rear first (0.52.0): bit 1 of the stands byte only while it
            // stands; moving, the speed's sign. A console before reads the
            // byte as a bool, so a moving train must still send 0.
            net::ConsoleState ways;
            ways.trains.push_back({.id = 1, .speed = 0.0f, .stands = true, .rear_first = true});
            ways.trains.push_back({.id = 2, .speed = -5.0f, .stands = false, .rear_first = true});
            ways.trains.push_back({.id = 3, .speed = 5.0f, .stands = false, .rear_first = false});
            const auto ways_bytes = net::encode_console_state(ways);
            const auto ways_back = net::decode_console_state(ways_bytes);
            check(ways_back && ways_back->trains.size() == 3 && ways_back->trains[0].stands && ways_back->trains[0].rear_first &&
                      !ways_back->trains[1].stands && ways_back->trains[1].rear_first && !ways_back->trains[2].stands &&
                      !ways_back->trains[2].rear_first,
                  "console_state: the way a train runs, standing and moving");
            {
                // The stands byte of the moving train (an old console's bool).
                net::WireReader r(ways_bytes);
                r.f32();
                r.u8();
                r.u8();
                r.u32(); // no users
                r.u32(); // trains
                std::uint8_t moving_byte = 0xFF;
                for (int i = 0; i < 2; ++i) {
                    r.u32();
                    r.u32();
                    r.u16();
                    r.u16();
                    r.u8();
                    r.u32();
                    r.u32();
                    r.f32();
                    const auto b = r.u8();
                    r.u32();
                    r.text_u32();
                    if (i == 1) moving_byte = b;
                }
                check(r.ok() && moving_byte == 0, "console_state: a moving rear-first train reads as moving to an older console");
            }
            net::ConsoleNext n{.train = 3, .back = true, .found = true, .rear_first = true, .after = 7, .after_name = u"Н1"};
            n.routes.push_back({.route = 555, .reverse = true, .main_track = true, .platform = true, .track_length = 850.0f, .distance = 1200.0f,
                                .station = u"Ст", .name = u"Маршрут"});
            const auto m = net::decode_console_next(net::encode_console_next(n));
            check(m && m->back && m->found && m->rear_first && m->after == 7 && m->after_name == u"Н1" && m->routes.size() == 1 &&
                      m->routes[0].route == 555 && m->routes[0].reverse && m->routes[0].main_track && m->routes[0].platform &&
                      !m->routes[0].wrong_way && m->routes[0].track_length == 850.0f && m->routes[0].name == u"Маршрут",
                  "console_next both ways");
            const auto ask = net::decode_console_next_ask(net::encode_console_next_ask({.train = 9, .back = true}));
            check(ask && ask->train == 9 && ask->back, "console_next's ask both ways");
        }

        // A consist by its cars, from the console only.
        net::ConsolePlace place;
        place.consist = u"Мой состав";
        place.max_velocity = 33.3f;
        place.cars = {{.folder = u"mdd_ed9m", .name = u"ed9m_g", .engine = true, .cold = true, .handbrake = 50.0f},
                      {.folder = u"mdd_ed9m", .name = u"ed9m_p", .flipped = true}};
        place.node = 1;
        place.offset = 20.5;
        place.forward = false;
        const auto bytes = net::encode_console_place(place);
        const auto back = net::decode_console_place(bytes);
        check(back && back->consist == place.consist && back->cars.size() == 2 && back->cars[0].engine && back->cars[0].cold &&
                  back->cars[1].flipped && back->cars[0].handbrake == 50.0f && back->node == 1 && back->offset == 20.5 && !back->forward,
              "console_place reads back");
        {
            // The name, kind and state after the cars (2026-11-21); an older
            // console's, without them, still reads: STATIC, cold.
            auto named = place;
            named.name = u"Пригородный";
            named.kind = 3;
            named.state = 2;
            const auto again = net::decode_console_place(net::encode_console_place(named));
            check(again && again->name == u"Пригородный" && again->kind == 3 && again->state == 2, "console_place's name, kind and state");
            auto old = net::encode_console_place(place);
            old.resize(old.size() - (4 + 2 + 1 + 4)); // no name (an empty u32 text), kind, state, notes
            const auto older = net::decode_console_place(old);
            check(older && older->cars.size() == 2 && older->name.empty() && older->kind == 0 && older->state == 0, "an older console's place");
        }
        std::size_t placed = 0;
        game.set_console_place([&](const net::ConsolePlace& p) {
            ++placed;
            return "placed " + std::to_string(p.cars.size());
        });
        game.received(4, P(Package::console_place), bytes);
        check(placed == 0, "a player's consist is dropped");
        game.received(6, P(Package::console_place), bytes);
        got = take(rec, 6);
        check(placed == 1 && got.size() == 1 && got[0].id == P(Package::console_reply), "the console's consist is placed and answered");
    }

    // The console.
    bool quit = false;
    check(game.kick("Bob", error) && rec.closed.contains(2), "Bob kicked");
    const auto words = server::command_words("add \"ED9M-0032 8 vag\" path 105");
    check(words.size() == 4 && words[1] == "ED9M-0032 8 vag", "quoted words keep their spaces");
    check(server::parse_time_of_day("06:30") == 6.5 * 3600.0 && !server::parse_time_of_day("25:00"), "times of day");
    static_cast<void>(quit);
}

// Fast positions (2026-11-26): the hello's answer says so; a PLAYER
// train's motion (0x45EE) goes to the other openRTS players; switched off,
// the players are told and it goes nowhere.
void fast_positions() {
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    double now = 0.0;
    game.tick(now);
    const auto hello = net::encode_openrts_hello();
    const auto features_of = [&](const server::ConnectionId c) -> std::optional<std::uint16_t> {
        std::optional<std::uint16_t> out;
        for (const auto& g : take(rec, c))
            if (g.id == P(Package::openrts_hello)) out = net::decode_openrts_hello(g.body);
        return out;
    };
    game.connected(1, "127.0.0.1:1");
    game.received(1, P(Package::login), login(u"Alice"));
    take_reply(rec, 1);
    game.received(1, P(Package::openrts_hello), hello);
    const auto alice_features = features_of(1);
    check(alice_features && (*alice_features & net::openrts_feature_fast_positions) != 0, "fast positions: on by default, in the hello's answer");
    check(game.add_train(new_train(car, 1, 45.0, 101), error) == 1u, "fast positions: train 1: " + error);
    check(game.assign(1, "Alice", error), "fast positions: train 1 to Alice: " + error);
    game.received(1, P(Package::snapshot), {});
    rec.out[1].clear();
    game.connected(2, "127.0.0.1:2");
    game.received(2, P(Package::login), login(u"Bob"));
    take_reply(rec, 2);
    game.received(2, P(Package::openrts_hello), hello);
    game.received(2, P(Package::snapshot), {});
    rec.out[2].clear();
    net::OpenrtsMotion m{.train = 1, .sent_ms = 1234, .node = 1, .offset = 50.0f, .direction = 0, .speed = 12.5f, .acceleration = 0.3f};
    const auto body = net::encode_openrts_motion(m);
    const auto back = net::decode_openrts_motion(body);
    check(back && back->train == 1 && back->sent_ms == 1234 && back->node == 1 && back->offset == 50.0f && back->speed == 12.5f &&
              back->acceleration == 0.3f && back->rear_cab == 0xFF && back->cab_car == 0xFFFF && body.size() == 28,
          "fast positions: the motion's 28 bytes read back (the cab end since 2026-11-28, its car since 2026-11-29)");
    {
        // Older openRTS's: 26 bytes (no cab car), 25 (no cab end either).
        auto older = body;
        older.resize(26);
        const auto with_end = net::decode_openrts_motion(older);
        check(with_end && with_end->cab_car == 0xFFFF && with_end->rear_cab == 0xFF, "a motion without the cab car reads");
        older.pop_back();
        const auto read = net::decode_openrts_motion(older);
        check(read && read->rear_cab == 0xFF && read->speed == 12.5f, "an older motion without the cab end reads");
        auto rear = m;
        rear.rear_cab = 1;
        rear.cab_car = 9;
        const auto again = net::decode_openrts_motion(net::encode_openrts_motion(rear));
        check(again && again->rear_cab == 1 && again->cab_car == 9, "the rear cab and its car told");
    }
    check(!net::decode_openrts_motion(net::Bytes(body.begin(), body.begin() + 20)), "fast positions: a short motion is refused");
    game.received(1, P(Package::openrts_train_motion), body);
    check(ids(take(rec, 2)) == std::vector<std::uint16_t>{P(Package::openrts_train_motion)} && take(rec, 1).empty(),
          "fast positions: Alice's train's motion reaches Bob, not her");
    m.train = 99;
    game.received(1, P(Package::openrts_train_motion), net::encode_openrts_motion(m));
    check(take(rec, 2).empty(), "fast positions: a train the server does not have goes nowhere");
    {
        // Its head and its way, apart (2026-11-29). Standing: no cab told,
        // the way it last moved; its driver in the rear cab (car 2): head
        // at its last car, routes from there; set to back: from its first
        // car; the head set here wins over the cab; both back to as told.
        auto h = game.head_of(1);
        check(h && !h->head_at_rear && h->motion == 0 && !h->rear_first, "no head told: unknown, the way it last moved");
        auto from_rear = m;
        from_rear.train = 1;
        from_rear.speed = 0.0f;
        from_rear.acceleration = 0.0f;
        from_rear.rear_cab = 1;
        from_rear.cab_car = 1;
        game.received(1, P(Package::openrts_train_motion), net::encode_openrts_motion(from_rear));
        take(rec, 2);
        h = game.head_of(1);
        check(h && h->head_at_rear == true && !h->head_by_dispatcher && h->cab_car == 1 && h->rear_first,
              "driven from the rear cab: the head at its last car, its routes from there");
        check(game.set_way(1, true, error) && game.head_of(1)->rear_first == false, "set to back: its routes from its first car");
        check(game.set_head(1, false, error) && game.head_of(1)->head_by_dispatcher && game.head_of(1)->head_at_rear == false &&
                  game.head_of(1)->rear_first == true,
              "the head set at its first car (over the cab), backing: routes from its last car");
        check(game.set_head(1, std::nullopt, error) && game.set_way(1, std::nullopt, error) && game.head_of(1)->head_at_rear == true &&
                  !game.head_of(1)->backing_set && game.head_of(1)->rear_first,
              "both as told again: the cab's head, head first");
        std::string unknown;
        check(!game.set_head(99, true, unknown) && !unknown.empty(), "no such train: refused");
        const std::vector<net::ConsoleHead> heads{{.train = 1, .head = 2, .head_by_dispatcher = true, .cab_car = 9, .way_set = 2, .motion = 1},
                                                  {.train = 4, .head = 0}};
        const auto heads_back = net::decode_console_heads(net::encode_console_heads(heads));
        check(heads_back && heads_back->size() == 2 && (*heads_back)[0].head == 2 && (*heads_back)[0].head_by_dispatcher &&
                  (*heads_back)[0].cab_car == 9 && (*heads_back)[0].way_set == 2 && (*heads_back)[0].motion == 1 && (*heads_back)[1].train == 4 &&
                  (*heads_back)[1].cab_car == 0xFFFF,
              "openrts_console_heads both ways");
        const std::vector<net::ConsoleWaitingRoute> waiting{
            {.train = 3, .why = u"junction 380 is on train 7's route", .waited = 42, .spans = {{.node = 12, .forward = false, .from = 30.5, .to = 2.0}}}};
        const auto waiting_back = net::decode_console_waiting(net::encode_console_waiting(waiting));
        check(waiting_back && waiting_back->size() == 1 && (*waiting_back)[0].train == 3 && (*waiting_back)[0].why == waiting[0].why &&
                  (*waiting_back)[0].waited == 42 && (*waiting_back)[0].spans.size() == 1 && !(*waiting_back)[0].spans[0].forward &&
                  (*waiting_back)[0].spans[0].from == 30.5,
              "openrts_console_waiting both ways");
        check(net::decode_console_waiting(net::encode_console_waiting({})).value().empty(), "no route waits: an empty list (clears them)");
        const std::vector<net::CrossingWireState> crossings{{.uid = 519, .state = 2, .flags = 0x9D, .barrier_position = 1.0f, .close_remaining = 0.0f},
                                                            {.uid = 520, .state = 1, .flags = 0x02, .barrier_position = 0.4f, .close_remaining = 6.5f}};
        const auto crossings_back = net::decode_crossings(net::encode_crossings(crossings));
        check(crossings_back && crossings_back->size() == 2 && (*crossings_back)[0].uid == 519 && (*crossings_back)[0].state == 2 &&
                  ((*crossings_back)[0].flags & 0x10) != 0 && ((*crossings_back)[0].flags & 0x80) != 0 &&
                  (*crossings_back)[1].barrier_position == 0.4f && (*crossings_back)[1].close_remaining == 6.5f,
              "server crossing state packet both ways");
        check(net::decode_crossings(net::encode_crossings({})).value().empty(), "empty crossing snapshot clears client state");
        const std::vector<net::ConsoleSegmentWait> segment_waits{{.segment = 5, .kind = 3, .why = u"стрелка 20 заперта диспетчером"},
                                                                 {.segment = 6, .kind = 1, .why = u"очередь после участка 5"}};
        const auto segment_waits_back = net::decode_console_segment_waits(net::encode_console_segment_waits(segment_waits));
        check(segment_waits_back && segment_waits_back->size() == 2 && (*segment_waits_back)[0].segment == 5 && (*segment_waits_back)[0].kind == 3 &&
                  (*segment_waits_back)[0].why == segment_waits[0].why && (*segment_waits_back)[1].kind == 1,
              "openrts_console_segment_waits both ways");
    }
    {
        // A car's whole view (2026-11-29): to the players who take it; they
        // get a light by car_light no more when its owner sends views, an
        // older openRTS still does.
        const auto views = net::encode_openrts_hello(net::openrts_features | net::openrts_feature_car_view);
        game.received(1, P(Package::openrts_hello), views);
        const auto answer = features_of(1);
        check(answer && (*answer & net::openrts_feature_car_view) != 0, "the server's hello says it relays car views");
        game.received(2, P(Package::openrts_hello), views);
        take(rec, 2);
        net::OpenrtsCarView view{.train = 1, .car = 0, .whole = true, .lights = {1, 0, 1}, .streams = {0, 1}};
        const net::CarLightState light{.train = 1, .car = 0, .light = 2, .lit = true};
        game.received(1, P(Package::openrts_car_view), net::encode_openrts_car_view(view));
        check(ids(take(rec, 2)) == std::vector<std::uint16_t>{P(Package::openrts_car_view)} && take(rec, 1).empty(),
              "car views: Alice's reaches Bob, not her");
        game.received(1, P(Package::car_light), net::encode_car_light(light));
        check(take(rec, 2).empty(), "car views: Bob takes them, so no car_light");
        game.received(2, P(Package::openrts_hello), hello);
        take(rec, 2);
        game.received(1, P(Package::openrts_car_view), net::encode_openrts_car_view(view));
        check(take(rec, 2).empty(), "car views: an older openRTS gets none");
        game.received(1, P(Package::car_light), net::encode_car_light(light));
        check(ids(take(rec, 2)) == std::vector<std::uint16_t>{P(Package::car_light)}, "car views: an older openRTS gets the light by car_light");
    }
    // Off: both told at once; a motion goes nowhere.
    game.set_fast_positions(false);
    const auto alice_off = features_of(1);
    const auto bob_off = features_of(2);
    check(alice_off && bob_off && (*alice_off & net::openrts_feature_fast_positions) == 0 && (*bob_off & net::openrts_feature_fast_positions) == 0,
          "fast positions off: the players are told");
    game.received(1, P(Package::openrts_train_motion), body);
    check(take(rec, 2).empty(), "fast positions off: the motion is dropped");
    game.set_fast_positions(true);
    const auto bob_on = features_of(2);
    check(bob_on && (*bob_on & net::openrts_feature_fast_positions) != 0, "fast positions on again: told");
}

// RTS's hand route from a console (0x4619): laid along the junctions as they
// stand, its junction held, the distance sent to everyone; -1 cancels.
// Helpers (помощник машиниста) and openRTS players (docs/server.md, "Helpers").
void helpers() {
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    double now = 0.0;
    game.tick(now);
    const auto hello = net::encode_openrts_hello();
    const auto notes = [&](const server::ConnectionId c) {
        std::vector<net::HelperNote> out;
        for (const auto& g : take(rec, c)) {
            if (g.id != P(Package::helper)) continue;
            if (const auto n = net::decode_helper_note(g.body)) out.push_back(*n);
        }
        return out;
    };
    // Alice (openRTS) drives train 1.
    game.connected(1, "127.0.0.1:1");
    game.received(1, P(Package::login), login(u"Alice"));
    take_reply(rec, 1);
    game.received(1, P(Package::openrts_hello), hello);
    {
        const auto got = ids(take(rec, 1));
        std::string list;
        for (const auto id : got) list += " " + std::to_string(id);
        check(got == std::vector<std::uint16_t>{P(Package::openrts_hello)}, "an openRTS player's hello is answered:" + list);
    }
    check(game.add_train(new_train(car, 1, 45.0, 101), error) == 1u, "train 1: " + error);
    check(game.assign(1, "Alice", error), "train 1 to Alice: " + error);
    game.received(1, P(Package::snapshot), {});
    rec.out[1].clear();
    // Bob (openRTS) walks in without a train; Carl (rts1.exe, no hello) waits.
    game.connected(2, "127.0.0.1:2");
    game.received(2, P(Package::login), login(u"Bob"));
    take_reply(rec, 2);
    game.received(2, P(Package::openrts_hello), hello);
    rec.out[2].clear();
    game.received(2, P(Package::snapshot), {});
    check(net::read_snapshot(rec.out[2]).ok(), "an openRTS player gets the world without a train");
    rec.out[2].clear();
    game.connected(3, "127.0.0.1:3");
    game.received(3, P(Package::login), login(u"Carl"));
    take_reply(rec, 3);
    game.received(3, P(Package::snapshot), {});
    check(rec.out[3] == net::Bytes{0x03, 0x47}, "rts1.exe without a train waits (0x4703): " + std::to_string(rec.out[3].size()) + " bytes");
    rec.out[3].clear();
    // Bob asks; Alice is asked; she takes him.
    game.received(2, P(Package::helper), net::encode_helper_note({.kind = net::HelperKind::ask, .train = 1}));
    auto alice = notes(1);
    auto bob = notes(2);
    check(alice.size() == 1 && alice[0].kind == net::HelperKind::asked && alice[0].nick == u"Bob" && alice[0].train == 1,
          "Alice: Bob asks to help on train 1");
    check(bob.size() == 1 && bob[0].kind == net::HelperKind::helping && bob[0].value == static_cast<std::uint8_t>(net::HelperState::waiting) &&
              bob[0].nick == u"Alice",
          "Bob: waiting for Alice");
    const auto bob_id = alice.empty() ? 0u : alice[0].user;
    game.received(1, P(Package::helper), net::encode_helper_note({.kind = net::HelperKind::answer, .train = 1, .user = bob_id, .value = 1}));
    alice = notes(1);
    bob = notes(2);
    check(bob.size() == 1 && bob[0].value == static_cast<std::uint8_t>(net::HelperState::helping), "Bob helps");
    check(alice.size() == 1 && alice[0].kind == net::HelperKind::helper && alice[0].value == 1 && alice[0].user == bob_id, "Alice: Bob is her helper");
    // Her cab goes to him, his hand to her; nobody else's.
    const auto cab = net::encode_helper_cab({.train = 1, .car = 0, .packed = {9, 9}});
    game.received(1, P(Package::helper_cab), cab);
    check(ids(take(rec, 2)) == std::vector<std::uint16_t>{P(Package::helper_cab)}, "Alice's cab reaches Bob");
    game.received(2, P(Package::helper_cab), cab);
    check(take(rec, 1).empty() && take(rec, 2).empty(), "Bob's cab of a train not his goes nowhere");
    const auto hand = net::encode_helper_input({.kind = net::HelperInputKind::operate, .train = 1, .car = 0, .id = 3, .state = 1});
    game.received(2, P(Package::helper_input), hand);
    check(ids(take(rec, 1)) == std::vector<std::uint16_t>{P(Package::helper_input)}, "Bob's hand reaches Alice");
    game.received(3, P(Package::helper_input), hand);
    check(take(rec, 1).empty(), "a player helping nobody works no cab");
    check(game.users().size() == 3 && game.users()[1].helping == 1, "the users: Bob helps on train 1");
    // Train 1 taken from Alice: the help ends.
    check(game.unassign(1, error), "train 1 back: " + error);
    // Its kind changed where it stands (PLAYER, nobody's still), and back.
    {
        const auto kind_of = [&] {
            for (const auto& s : game.standing_trains())
                if (s.id == 1) return static_cast<int>(s.kind);
            return -1;
        };
        check(kind_of() == 0, "train 1 STATIC once taken back");
        check(game.set_kind(1, 1, error) && kind_of() == 1, "train 1 made PLAYER where it stands: " + error);
        check(!game.set_kind(1, 2, error), "TRAFFIC is not given by hand");
        check(game.set_kind(1, 0, error) && kind_of() == 0, "train 1 STATIC again");
    }
    game.tick(now += 0.1);
    bob = notes(2);
    alice = notes(1);
    check(bob.size() == 1 && bob[0].kind == net::HelperKind::helping && bob[0].value == static_cast<std::uint8_t>(net::HelperState::ended),
          "Bob's help ends with the train taken away");
    check(alice.size() == 1 && alice[0].kind == net::HelperKind::helper && alice[0].value == 0, "Alice: Bob helps no more");
    // Alice again; Bob asks; she refuses.
    check(game.assign(1, "Alice", error), "train 1 to Alice again");
    rec.out[1].clear();
    game.received(2, P(Package::helper), net::encode_helper_note({.kind = net::HelperKind::ask, .train = 1}));
    notes(1);
    notes(2);
    game.received(1, P(Package::helper), net::encode_helper_note({.kind = net::HelperKind::answer, .train = 1, .user = bob_id, .value = 0}));
    bob = notes(2);
    check(bob.size() == 1 && bob[0].value == static_cast<std::uint8_t>(net::HelperState::refused), "Bob refused");
    // Carl (no hello) cannot: helpers are openRTS's.
    check(!game.set_helper("Carl", 1, error), "rts1.exe is no helper yet: " + error);
    // The dispatcher makes Bob the helper; Alice leaves: it ends.
    check(game.set_helper("Bob", 1, error), "the dispatcher's helper: " + error);
    notes(1);
    bob = notes(2);
    check(bob.size() == 1 && bob[0].value == static_cast<std::uint8_t>(net::HelperState::helping), "Bob helps (the dispatcher)");
    game.closed(1);
    bob = notes(2);
    check(bob.size() == 1 && bob[0].value == static_cast<std::uint8_t>(net::HelperState::ended), "Alice gone: Bob's help ends");
}

// A station route's segment on the switch track: set, the train on it,
// the train gone past it (rts_server.exe 0x46A348's states 1, 3, 4).
void station_segments() {
    auto network = switch_track();
    const auto car = car_definition();
    // Point A on node 1 (60 m), track B on node 3 (20 m to 50 m); the route
    // A -> B through junction 20 at branch 1.
    formats::RouteDatabase db;
    formats::RoutePoint a{.name = "A", .type = 1, .station = "S"};
    a.point1.position = {.x = 0.0, .z = 60.0};
    formats::RoutePoint b{.name = "B", .type = 2, .station = "S"};
    b.point1.position = {.x = 1.5, .z = 120.0};
    b.point2 = formats::RouteTrackPlace{.position = {.x = 1.5, .z = 150.0}};
    db.points = {a, b};
    db.routes = {{.id = 7, .name = "A => B", .station = "S", .start = "A", .end = "B"}};
    db.paths = {{.route = 7, .priority = 1, .junctions = {{.position = {}, .value = 1}}}};
    const auto routes = server::StationRoutes::build(*network, db);
    check(routes.paths().size() == 1 && routes.paths()[0].forward && routes.paths()[0].junctions.size() == 1,
          "the station route laid through junction 20: " + routes.summary() + " " +
              (routes.paths().empty() ? std::string() : routes.paths()[0].problem));
    if (routes.paths().empty() || !routes.paths()[0].forward) return;

    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.consoles = true;
    server::GameServer game(rec, options, *network, nullptr);
    game.set_station_routes(&routes);
    std::string error;
    double now = 0.0;
    game.tick(now);
    check(game.add_train(new_train(car, 1, 40.0, 101), error) == 1u, "a train before the route");
    game.connected(1, "127.0.0.1:1");
    game.received(1, P(Package::login), login(u"Alice"));
    take_reply(rec, 1);
    check(game.assign(1, "Alice", error), "Alice drives it: " + error);
    game.received(1, P(Package::snapshot), {});
    rec.out[1].clear();
    game.connected(2, "127.0.0.1:2");
    game.received(2, P(Package::console_login), login(u"DSP"));
    take_reply(rec, 2);
    game.received(2, P(Package::snapshot), {});
    rec.out[2].clear();

    check(network->junction(20)->selected == 0, "junction 20 at its main branch");
    const auto id = game.add_segment({.train = 1, .route = 7}, error);
    check(id.has_value(), "the segment queued: " + error);
    game.tick(now += 0.05);
    auto list = game.segments();
    check(list.size() == 1 && list[0].state == 1 && list[0].thrown == 1, "set at the next step: its junction thrown");
    check(network->junction(20)->selected == 1 && game.route_junctions(1) == std::vector<std::uint32_t>{20},
          "junction 20 at branch 1, held for the train's route");
    // Where Alice says her train is (0x4603), from a train put there.
    const auto move_to = [&](const std::uint32_t node, const double front) {
        simulation::Train ghost({{.definition = &car}, {.definition = &car}});
        std::string why;
        check(ghost.place(*network, node, front, true, &why), "a place for the train: " + why);
        auto pos = net::position_of(ghost);
        if (!pos) return;
        pos->speed = 0.0f;
        game.received(1, P(Package::train_pos), net::encode_train_pos(1, *pos));
        game.tick(now += 0.05);
    };
    move_to(3, 40.0);
    list = game.segments();
    check(list.size() == 1 && list[0].state == 3, "the train on it: state 3");
    move_to(3, 95.0);
    list = game.segments();
    check(list.size() == 1 && list[0].state == 4, "the train past it: state 4");
    game.tick(now += 0.05);
    check(game.segments().empty(), "and it goes at the next step");
    bool states[5]{}, gone = false;
    for (const auto& g : take(rec, 2)) {
        if (g.id == P(Package::route_segment_state)) {
            if (const auto s = net::decode_route_segment_state(g.body); s && s->state < 5) states[s->state] = true;
        }
        gone = gone || g.id == P(Package::route_segment_cancel);
    }
    check(states[1] && states[3] && states[4] && gone, "the console got states 1, 3, 4 (0x450E), then 0x450D");
    // Refused: no such station route; a train that is not there.
    check(!game.add_segment({.train = 1, .route = 8}, error) && error == "no station route 8", "an unknown station route refused");
    check(!game.add_segment({.train = 9, .route = 7}, error) && error == "no train 9", "an unknown train refused");
}

// A segment that cannot be set says why, in the log once and to the
// consoles under it (2026-12-05: segments waited without a word, their
// junctions held, and the dispatchers took it for the signalling broken).
void segment_waits() {
    auto network = switch_track();
    const auto car = car_definition();
    formats::RouteDatabase db;
    formats::RoutePoint a{.name = "A", .type = 1, .station = "S"};
    a.point1.position = {.x = 0.0, .z = 60.0};
    formats::RoutePoint b{.name = "B", .type = 2, .station = "S"};
    b.point1.position = {.x = 1.5, .z = 120.0};
    b.point2 = formats::RouteTrackPlace{.position = {.x = 1.5, .z = 150.0}};
    db.points = {a, b};
    db.routes = {{.id = 7, .name = "A => B", .station = "S", .start = "A", .end = "B"}};
    db.paths = {{.route = 7, .priority = 1, .junctions = {{.position = {}, .value = 1}}}};
    const auto routes = server::StationRoutes::build(*network, db);
    if (routes.paths().empty() || !routes.paths()[0].forward) {
        check(false, "the station route laid through junction 20");
        return;
    }
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.consoles = true;
    server::GameServer game(rec, options, *network, nullptr);
    game.set_station_routes(&routes);
    std::string error;
    double now = 0.0;
    game.tick(now);
    check(game.add_train(new_train(car, 1, 40.0, 101), error) == 1u, "a train before the route");
    game.connected(2, "127.0.0.1:2");
    game.received(2, P(Package::console_login), login(u"DSP"));
    take_reply(rec, 2);
    game.received(2, P(Package::snapshot), {});
    rec.out[2].clear();
    // The consoles' last word on the segments waiting.
    const auto told = [&]() -> std::optional<std::vector<net::ConsoleSegmentWait>> {
        std::optional<std::vector<net::ConsoleSegmentWait>> last;
        for (const auto& g : take(rec, 2)) {
            if (g.id == P(Package::openrts_console_segment_waits)) last = net::decode_console_segment_waits(g.body);
        }
        return last;
    };
    const auto logged = [&](const std::string& part) {
        bool found = false;
        for (const auto& line : game.take_log()) found = found || line.find(part) != std::string::npos;
        return found;
    };

    // The dispatcher locks junction 20 at its main branch: the segment waits.
    check(game.set_junction(20, 0, true, error), "junction 20 locked: " + error);
    (void)game.take_log();
    const auto id = game.add_segment({.train = 1, .route = 7}, error);
    check(id.has_value(), "the segment queued: " + error);
    game.tick(now += 1.1);
    auto list = game.segments();
    check(list.size() == 1 && list[0].state == 0 && list[0].waits_kind == 3 && list[0].waits == "junction 20 is locked by the dispatcher",
          "it waits, and says why: " + (list.empty() ? std::string() : list[0].waits));
    check(logged("segment " + std::to_string(id.value_or(0)) + " (train 1 (No. 101)) waits: junction 20 is locked by the dispatcher"),
          "the log says it");
    // The consoles hear of it with their next state (sent before the step).
    game.tick(now += 1.1);
    auto waits = told();
    check(waits && waits->size() == 1 && (*waits)[0].segment == id.value_or(0) && (*waits)[0].kind == 3 &&
              (*waits)[0].why == u"junction 20 is locked by the dispatcher",
          "the console is told why");
    // Still so: not logged again.
    check(!logged("waits:"), "the same reason noted once");
    // Unlocked: set, nothing waits.
    check(game.set_junction(20, std::nullopt, false, error), "junction 20 unlocked: " + error);
    game.tick(now += 1.1);
    list = game.segments();
    check(list.size() == 1 && list[0].state == 1 && list[0].waits_kind == 0 && list[0].waits.empty(), "set: it waits no more");
    game.tick(now += 1.1);
    waits = told();
    check(waits && waits->empty(), "the console's list cleared");
}

void hand_route() {
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.consoles = true;
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    game.tick(0.0);
    check(game.add_train(new_train(car, 1, 40.0, 101), error) == 1u, "a train for the route");
    game.connected(1, "127.0.0.1:1");
    game.received(1, P(Package::console_login), login(u"DSP"));
    take_reply(rec, 1);
    game.received(1, P(Package::snapshot), {});
    rec.out[1].clear();
    // The console throws junction 20 to branch 1 (as RTS's console), then the length.
    {
        net::WireWriter w;
        w.u32(19);
        w.u32(1);
        w.u8(0);
        game.received(1, P(Package::junction), w.data());
    }
    check(network->junction(20)->selected == 1, "the console's junction thrown");
    {
        net::WireWriter w;
        w.u32(1);
        w.f32(100.0f);
        w.u8(0);
        game.received(1, P(Package::route_left), w.data());
    }
    bool sent = false;
    for (const auto& g : take(rec, 1)) {
        if (g.id != P(Package::route_left)) continue;
        net::WireReader r(g.body);
        const auto train = r.u32();
        const auto left = r.f32();
        sent = train == 1 && std::abs(left - 100.0f) < 0.5f;
    }
    check(sent, "everyone gets the route's length (0x4619)");
    const auto held = game.route_junctions(1);
    check(held.size() == 1 && held[0] == 20, "its junction held: " + std::to_string(held.size()));
    // Along the junction as it stands: branch 1.
    {
        net::WireWriter w;
        w.u32(19);
        w.u32(0);
        w.u8(0);
        game.received(1, P(Package::junction), w.data()); // the dispatcher may still throw it
    }
    // Cancelled: -1 to everyone, the junction free.
    take(rec, 1);
    {
        net::WireWriter w;
        w.u32(1);
        w.f32(-1.0f);
        w.u8(0);
        game.received(1, P(Package::route_left), w.data());
    }
    bool cancelled = false;
    for (const auto& g : take(rec, 1)) {
        if (g.id != P(Package::route_left)) continue;
        net::WireReader r(g.body);
        r.u32();
        cancelled = r.f32() < 0.0f;
    }
    check(cancelled && game.route_junctions(1).empty(), "cancelled: -1, the junction free");
}

// Routes set on the map (2026-12-03): why a way is not found, said plainly;
// the way shown is the way set or nothing; a route coming the other way
// over the track refused even with no junction between (a single-track
// stretch).
void map_routes() {
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    game.tick(0.0);
    // A on node 1 heading for the junction (its head at 45 m, rear at 13 m),
    // a PLAYER train (its driver's places taken).
    auto a = new_train(car, 1, 45.0, 101);
    a.kind = 1;
    check(game.add_train(std::move(a), error) == 1u, "train A: " + error);
    // B on node 2 facing back towards the junction (its head at 60 m).
    auto b = new_train(car, 2, 60.0, 102);
    b.forward = false;
    check(game.add_train(std::move(b), error) == 2u, "train B: " + error);
    game.tick(0.05);

    server::GameServer::RouteRequest behind;
    behind.end = simulation::TrackLocation{1, 5.0, true};
    const auto back = game.preview_route(1, behind);
    check(!back.ok && back.error.find("behind the train") != std::string::npos, "an end behind the train is said so: " + back.error);
    ui::set_ui_language(ui::UiLanguage::russian);
    const auto back_ru = game.preview_route(1, behind);
    check(back_ru.error.rfind("конец маршрута позади поезда", 0) == 0, "and in Russian: " + back_ru.error);
    ui::set_ui_language(ui::UiLanguage::english);

    server::GameServer::RouteRequest wrong_branch;
    wrong_branch.end = simulation::TrackLocation{3, 50.0, true};
    wrong_branch.branches[20] = 0;
    const auto branch = game.preview_route(1, wrong_branch);
    check(!branch.ok && branch.error.find("branches chosen") != std::string::npos, "a branch that does not lead there: " + branch.error);

    // The track sections (2026-12-03): B stands on node 2 (60-92 m), no
    // signal on it. A train route onto it is refused; a shunting order and a
    // reception by the invitation signal end 5 m short of B's cars.
    server::GameServer::RouteRequest ahead;
    ahead.end = simulation::TrackLocation{2, 50.0, true};
    const auto occupied = game.preview_route(1, ahead);
    check(!occupied.ok && occupied.error.find("stands on the track it ends on") != std::string::npos,
          "a train route onto B's track refused: " + occupied.error);
    {
        std::string why;
        check(!game.set_requested_route(1, ahead, why) && game.route_junctions(1).empty(), "and not set: " + why);
    }
    server::GameServer::RouteRequest onto = ahead;
    onto.end = simulation::TrackLocation{2, 80.0, true};
    onto.shunting = true;
    const auto shunt = game.preview_route(1, onto);
    const auto shunt_end = shunt.leg.spans.empty() ? simulation::RouteSpan{} : shunt.leg.spans.back();
    check(shunt.ok && shunt_end.node == 2 && std::abs(shunt_end.to - 55.0) < 0.5, "a shunting order onto B: to 55 m (" + shunt.error + ")");
    onto.shunting = false;
    onto.invitation = true;
    const auto invited = game.preview_route(1, onto);
    const auto invited_end = invited.leg.spans.empty() ? simulation::RouteSpan{} : invited.leg.spans.back();
    check(invited.ok && invited_end.node == 2 && std::abs(invited_end.to - 55.0) < 0.5, "by the invitation signal: to 55 m too");
    // The rest by the invitation signal, short of B.
    ahead.invitation = true;
    const auto shown = game.preview_route(1, ahead);
    check(shown.ok && shown.warning.empty() && shown.leg.junctions.size() == 1, "A's way to node 2: " + shown.error);
    if (shown.ok && !shown.leg.junctions.empty()) {
        auto other = shown.leg;
        other.junctions[0].branch = 1;
        std::string result;
        check(!game.set_requested_route(1, ahead, result, &other) && result.find("the way changed") != std::string::npos &&
                  game.route_junctions(1).empty(),
              "another way than the one shown: nothing set (" + result + ")");
        check(game.set_requested_route(1, ahead, result, &shown.leg) && result.find("invitation") != std::string::npos,
              "the way shown is set: " + result);
        check(game.route_request(1) && game.route_request(1)->invitation, "kept as a reception by the invitation signal");
    }
    // B towards the junction over the stretch of node 2 A's route runs on
    // the other way: no junction shared, still refused.
    server::GameServer::RouteRequest towards;
    towards.end = simulation::TrackLocation{2, 10.0, false};
    const auto oncoming = game.preview_route(2, towards);
    check(oncoming.ok && oncoming.warning.find("the other way") != std::string::npos, "B's way shown with why it cannot be set: " + oncoming.warning);
    std::string result;
    check(!game.set_requested_route(2, towards, result) && result.find("the other way") != std::string::npos && game.route_junctions(2).empty(),
          "B's route against A's refused: " + result);
    // A's route cancelled with A standing just short of its junction
    // (2026-12-06): A can stop short of it, nothing held.
    check(game.cancel_route(1, error) && game.route_junctions(1).empty() && game.releasing_routes().empty(),
          "A standing: its route cancelled, its junction free: " + error);
    check(game.set_requested_route(1, ahead, result), "A's route set again: " + result);
    // A going at 5 m/s as its driver says (0x4603), its front 55 m short of
    // the junction (along its route): within its reach (10 m + 5 m/s × 5 s
    // + 31 m braking).
    game.connected(1, "127.0.0.1:1");
    game.received(1, P(Package::login), login(u"Alice"));
    take_reply(rec, 1);
    check(game.assign(1, "Alice", error), "A given to its driver: " + error);
    game.received(1, P(Package::snapshot), {});
    rec.out[1].clear();
    double clock = 0.05;
    const auto drive = [&](const float speed) {
        simulation::Train ghost({{.definition = &car}, {.definition = &car}});
        std::string why;
        check(ghost.place(*network, 1, 45.0, true, &why), "a place for A: " + why);
        auto pos = net::position_of(ghost);
        if (!pos) return;
        pos->speed = speed;
        for (auto& c : pos->cars) c.speed = speed;
        game.received(1, P(Package::train_pos), net::encode_train_pos(1, *pos));
    };
    drive(5.0f);
    {
        const auto listed = game.trains();
        const auto it = std::find_if(listed.begin(), listed.end(), [](const auto& t) { return t.id == 1; });
        check(it != listed.end() && std::abs(it->speed - 5.0f) < 0.01f && it->where.find("at 13.0") != std::string::npos,
              "A going at 5 m/s on the server, its rear where it was: " +
                  (it == listed.end() ? std::string("-") : it->where + " " + std::to_string(it->speed)));
    }
    // A's route cancelled with A going towards its junction (approach
    // locking, 2026-12-03): its signals closed, its junction held 3 minutes
    // more, its way kept against B's; A's own route laid again over it as
    // it stands takes it back.
    check(game.cancel_route(1, error) && game.route_junctions(1).empty(), "A's route cancelled: " + error);
    auto held = game.releasing_routes();
    check(held.size() == 1 && held[0].train == 1 && held[0].junctions == std::vector<std::uint32_t>{20} && held[0].left > 170.0 &&
              held[0].to > held[0].from,
          "A approaches: its junction held 3 minutes more");
    check(server::route_cancelled_text(game, 1).find("held 180 s more") != std::string::npos,
          "the console says so: " + server::route_cancelled_text(game, 1));
    check(!game.set_requested_route(2, towards, result) && game.route_junctions(2).empty(), "B still refused: " + result);
    const auto branch_now = network->junction(20)->selected;
    check(!game.set_junction(20, 1 - branch_now, std::nullopt, error) && error.find("held") != std::string::npos &&
              network->junction(20)->selected == branch_now,
          "the dispatcher cannot throw it: " + error);
    server::GameServer::RouteRequest aside;
    aside.end = simulation::TrackLocation{3, 50.0, true};
    check(!game.set_requested_route(1, aside, result) && result.find("held") != std::string::npos, "nor A's route the other branch: " + result);
    check(game.set_requested_route(1, ahead, result) && game.releasing_routes().empty() && !game.route_junctions(1).empty(),
          "A's route again over it as it stands: its own again (" + result + ")");
    check(game.cancel_route(1, error) && game.releasing_routes().size() == 1, "cancelled again: held again");
    // A still going (its driver saying so each half second, from the same
    // place): held its 3 minutes.
    for (int i = 0; i < 300; ++i) {
        drive(5.0f);
        game.tick(clock += 0.5);
    }
    held = game.releasing_routes();
    check(held.size() == 1 && held[0].left < 31.0, "2.5 minutes on: still held");
    for (int i = 0; i < 70; ++i) {
        drive(5.0f);
        game.tick(clock += 0.5);
    }
    check(game.releasing_routes().empty(), "3 minutes on: free");
    // Held again, then A stops short of it: free at the next step.
    check(game.set_requested_route(1, ahead, result) && game.cancel_route(1, error) && game.releasing_routes().size() == 1,
          "set and cancelled once more, A going: held");
    drive(0.0f);
    game.tick(clock += 0.5);
    check(game.releasing_routes().empty(), "A stopped short of it: free at once");
    const auto log = game.take_log();
    check(std::any_of(log.begin(), log.end(), [](const std::string& l) { return l.find("its junctions free") != std::string::npos; }),
          "and the log says so");
    check(game.set_requested_route(2, towards, result), "then B's route is set: " + result);
}

// Over TCP with openRTS's own client: the reply, the assignment, the world.
void over_tcp() {
    auto network = switch_track();
    const auto car = car_definition();
    server::TcpServer tcp;
    std::string error;
    if (!tcp.listen(0, error, true)) {
        check(false, "listen: " + error);
        return;
    }
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 2);
    options.season = 2;
    options.counts = {20, 0, 0, 0};
    server::GameServer game(tcp, options, *network, nullptr);
    std::atomic<bool> done = false;
    std::thread pump([&] {
        const auto start = std::chrono::steady_clock::now();
        while (!done) {
            for (auto& e : tcp.take_events()) {
                if (e.kind == server::NetEvent::Kind::connected) game.connected(e.connection, e.address);
                if (e.kind == server::NetEvent::Kind::package) game.received(e.connection, e.id, e.body);
                if (e.kind == server::NetEvent::Kind::closed) game.closed(e.connection);
            }
            // The dispatcher gives the player a train once it has logged in.
            static bool given = false;
            if (!given) {
                for (const auto& u : game.users()) {
                    if (u.nick != "Looper" || !u.connected) continue;
                    std::string why;
                    if (const auto id = game.add_train(new_train(car, 1, 45.0, 101), why)) game.assign(*id, "Looper", why);
                    given = true;
                }
            }
            game.tick(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    net::RtsConnection client;
    const auto result = client.connect("127.0.0.1:" + std::to_string(tcp.port()), u"Looper", 5000);
    check(result.ok(), "openRTS's client logs in over TCP: " + result.error);
    if (result.ok()) {
        check(result.reply->route == u"testroute" && result.reply->season == 2 && result.reply->counts[0] == 20, "its reply");
        bool asked = false, ended = false;
        net::WireWriter world;
        bool collecting = false;
        const auto start = std::chrono::steady_clock::now();
        while (!ended && std::chrono::steady_clock::now() - start < std::chrono::seconds(10)) {
            for (auto& package : client.receive()) {
                if (!asked) {
                    const auto assign = package.id == P(Package::train_assign) ? net::decode_train_assign(package.body) : std::nullopt;
                    if (assign && assign->assign.mine) {
                        client.send(P(Package::snapshot), {});
                        asked = true;
                    }
                    continue;
                }
                if (package.id == P(Package::login) && package.body.empty()) collecting = true;
                if (!collecting) continue;
                world.frame(package.id, package.body);
                if (package.id == P(Package::snapshot)) ended = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        check(asked, "the dispatcher's train reaches the player");
        const auto read = net::read_snapshot(world.data());
        check(ended && read.ok() && read.snapshot.trains.size() == 1 && read.snapshot.trains[0].mine(), "the world comes whole with its train");
    }
    client.close();
    done = true;
    pump.join();
    tcp.stop();
}

// The positions by UDP (experimental, net/datagram.hpp): on the loopback
// the server offers a token, the player's hellos are answered, a motion
// goes up and down by UDP, and without answers the player is back on TCP.
void over_udp() {
    {
        const auto d = net::make_datagram(net::DatagramKind::package, 0x0123456789ABCDEFull, net::Bytes{1, 2, 3});
        const auto back = net::read_datagram(d);
        check(back && back->kind == net::DatagramKind::package && back->token == 0x0123456789ABCDEFull && back->payload.size() == 3 &&
                  back->payload[2] == 3,
              "a datagram written and read back");
        check(!net::read_datagram(net::Bytes{'x', 'R', 'U', '1', 1, 0, 0, 0, 0, 0, 0, 0, 0}), "a stranger's datagram refused");
        const auto offer = net::decode_openrts_udp_offer(net::encode_openrts_udp_offer({.token = 77, .port = 800}));
        check(offer && offer->token == 77 && offer->port == 800, "the offer written and read back");
    }
    auto network = switch_track();
    server::TcpServer tcp;
    std::string error;
    if (!tcp.listen(0, error, true)) {
        check(false, "listen: " + error);
        return;
    }
    check(tcp.datagram_port() == tcp.port(), "UDP on the TCP port's number");
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 2);
    options.counts = {20, 0, 0, 0};
    options.udp_positions = true;
    server::GameServer game(tcp, options, *network, nullptr);
    std::atomic<bool> done = false;
    std::mutex seen_mutex;
    std::vector<net::Bytes> motions; // 0x45EE as the server took them
    // The game is the pump's: the player's connection read there, UDP off asked of it.
    std::atomic<server::ConnectionId> connection = 0;
    std::atomic<bool> udp_off = false;
    std::thread pump([&] {
        const auto start = std::chrono::steady_clock::now();
        while (!done) {
            for (auto& e : tcp.take_events()) {
                if (e.kind == server::NetEvent::Kind::connected) {
                    connection = e.connection; // the one player
                    game.connected(e.connection, e.address);
                }
                if (e.kind == server::NetEvent::Kind::package) {
                    if (e.id == 0x45EE) {
                        std::lock_guard lock(seen_mutex);
                        motions.push_back(e.body);
                        continue;
                    }
                    game.received(e.connection, e.id, e.body);
                }
                if (e.kind == server::NetEvent::Kind::closed) game.closed(e.connection);
            }
            if (udp_off.exchange(false)) game.set_udp_positions(false);
            game.tick(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    net::RtsConnection client;
    const auto result = client.connect("127.0.0.1:" + std::to_string(tcp.port()), u"Udper", 5000);
    check(result.ok(), "the player logs in: " + result.error);
    if (result.ok()) {
        client.send(P(Package::openrts_hello), net::encode_openrts_hello());
        std::optional<net::OpenrtsUdpOffer> offer;
        const auto until = [](const double seconds) { return std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds); };
        for (auto end = until(5.0); !offer && std::chrono::steady_clock::now() < end;) {
            for (auto& package : client.receive())
                if (package.id == P(Package::openrts_udp_offer)) offer = net::decode_openrts_udp_offer(package.body);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        check(offer && offer->token != 0 && offer->port == tcp.port(), "the server offers its UDP after the hello");
        if (offer) {
            check(client.open_datagrams(offer->token, offer->port), "the player's UDP socket");
            for (auto end = until(5.0); !client.datagrams_live() && std::chrono::steady_clock::now() < end;)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            check(client.datagrams_live(), "the hello answered");
            // Up: the server takes the motion by UDP.
            const net::Bytes body{9, 8, 7, 6};
            check(client.send_datagram(0x45EE, body), "a motion sent by UDP");
            bool up = false;
            for (auto end = until(3.0); !up && std::chrono::steady_clock::now() < end;) {
                {
                    std::lock_guard lock(seen_mutex);
                    up = !motions.empty() && motions.front() == body;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            check(up, "the server takes it");
            // Down: the server's to this player by UDP.
            net::WireWriter frame;
            frame.frame(0x45EE, net::Bytes{5, 4});
            check(connection != 0 && tcp.send_datagram(connection, frame.data()), "the server sends one by UDP");
            bool down = false;
            for (auto end = until(3.0); !down && std::chrono::steady_clock::now() < end;) {
                for (auto& package : client.receive()) down = down || (package.id == 0x45EE && package.body == net::Bytes{5, 4});
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            check(down, "the player takes it with the TCP ones");
            // Off: no answers, back to TCP in 3 s.
            udp_off = true;
            for (auto end = until(5.0); client.datagrams_live() && std::chrono::steady_clock::now() < end;)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            check(!client.datagrams_live() && !client.send_datagram(0x45EE, body), "without answers the player is on TCP again");
            check(!tcp.send_datagram(connection, frame.data()), "and the server too");
        }
    }
    client.close();
    done = true;
    pump.join();
    tcp.stop();
}

// The numbers a TDB writes (TrackNodes ( n, TrItemTable ( n) and its
// junction nodes, read from its text, not through formats.
struct WrittenCounts {
    std::uint32_t nodes{}, items{}, junctions{};
};
WrittenCounts written_counts(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(input)), {});
    std::string text; // UTF-16: its ASCII half is enough for keywords and digits
    const bool wide = bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF;
    for (std::size_t i = wide ? 2 : 0; i < bytes.size(); i += wide ? 2 : 1) text.push_back(bytes[i]);
    const auto number_after = [&](const std::string& key) -> std::uint32_t {
        const auto at = text.find(key);
        if (at == std::string::npos) return 0;
        const auto open = text.find('(', at);
        return open == std::string::npos ? 0u : static_cast<std::uint32_t>(std::strtoul(text.c_str() + open + 1, nullptr, 10));
    };
    WrittenCounts counts{.nodes = number_after("TrackNodes"), .items = number_after("TrItemTable"), .junctions = 0};
    for (auto at = text.find("TrJunctionNode"); at != std::string::npos; at = text.find("TrJunctionNode", at + 1)) ++counts.junctions;
    return counts;
}

// UTF-8 text as a UTF-16LE file with a BOM, and back.
std::string utf16_bytes(const std::string_view text) {
    std::string out("\xFF\xFE", 2);
    for (const auto c : net::from_utf8(text)) {
        out.push_back(static_cast<char>(c & 0xFF));
        out.push_back(static_cast<char>(c >> 8));
    }
    return out;
}

std::string utf8_of(const std::string_view bytes) {
    std::u16string text;
    for (std::size_t i = 2; i + 1 < bytes.size(); i += 2) {
        text.push_back(static_cast<char16_t>(static_cast<unsigned char>(bytes[i]) | (static_cast<unsigned char>(bytes[i + 1]) << 8)));
    }
    return net::to_utf8(text);
}

// The route database written as rts_server.exe's "save all" writes it: the
// units and the types replaced, the rest as it was.
void route_database() {
    const std::string text =
        "SIMISA@@@@@@@@@@JINX1R0t______\r\n\r\n"
        "RoutePoints ( 1 \r\n\tRoutePoint ( \r\n\t\tName ( \"1\" )\r\n\t\tPointType ( 2 )\r\n\t)\r\n)\r\n"
        "SignalTypeShownAsNormal ( \"t_old\" )\r\n"
        "SignalUnits ( 2 \r\n"
        "\tSignalUnit ( \r\n\t\tPosition ( -4497 14555 902.8710 15.3226 -891.6260 )\r\n\t\tNumSigItems ( 1 )\r\n"
        "\t\tName ( \"Ч1\")\r\n\t\tUnitFlags ( 00000001 )\r\n\t\tDefaultAspect ( STOP )\r\n\t)\r\n"
        "\tSignalUnit ( \r\n\t\tPosition ( -4497 14554 865.8020 14.8220 964.5350 )\r\n\t\tNumSigItems ( 2 )\r\n"
        "\t\tUnitFlags ( 00000004 )\r\n\t\tDefaultAspect ( STOP )\r\n\t)\r\n"
        ")";
    const auto read = formats::parse_route_database(utf16_bytes(text));
    check(read.ok() && read.signal_units.size() == 2 && read.signal_units[0].name == "Ч1" && read.signal_units[0].flags == 1 &&
              read.signal_units[1].flags == 4 && read.signal_units[1].items == 2 && read.shown_as_normal == std::vector<std::string>{"t_old"},
          "a route database read: units, names, flags, the type shown as normal");
    auto changed = read;
    changed.signal_units[0].flags = 0x5;
    changed.signal_units[0].default_aspect = "CLEAR_2";
    changed.shown_as_normal = {"T_Stop_R"};
    std::string error;
    const auto bytes = formats::write_route_database(utf16_bytes(text), changed, error);
    check(bytes.size() > 2 && static_cast<unsigned char>(bytes[0]) == 0xFF && static_cast<unsigned char>(bytes[1]) == 0xFE,
          "written as UTF-16LE with a BOM: " + error);
    const auto again = formats::parse_route_database(bytes);
    check(again.ok() && again.signal_units.size() == 2 && again.signal_units[0].flags == 5 && again.signal_units[0].default_aspect == "CLEAR_2" &&
              again.signal_units[0].name == "Ч1" && again.signal_units[1].flags == 4 &&
              std::abs(again.signal_units[1].position.z - 964.535) < 1e-3 && again.shown_as_normal == std::vector<std::string>{"T_Stop_R"},
          "read back: the units and the types as written");
    const auto written = utf8_of(bytes);
    check(written.find("RoutePoint ( \r\n\t\tName ( \"1\" )") != std::string::npos && written.find("t_old") == std::string::npos &&
              written.find("\t\tName ( \"Ч1\")\r\n\t\tUnitFlags ( 00000005 )\r\n\t\tDefaultAspect ( CLEAR_2 )") != std::string::npos &&
              written.rfind("SIMISA@@@@@@@@@@JINX1R0t______\r\n\r\nSignalTypeShownAsNormal ( \"T_Stop_R\" )\r\n", 0) == 0,
          "the rest as it was, the type after the header, the units as RTS writes them");
    const auto fresh = formats::write_route_database({}, changed, error);
    check(formats::parse_route_database(fresh).signal_units.size() == 2, "and a new one when the route had none");

    // The station routes' part, as Kuban's database writes it.
    const std::string routes_text =
        "SIMISA@@@@@@@@@@JINX1R0t______\r\n\r\n"
        "RoutePoints ( 2 \r\n"
        "\tRoutePoint ( \r\n\t\tName ( \"4БП\" )\r\n\t\tPointType ( 2 )\r\n\t\tFlags ( 00000008 )\r\n"
        "\t\tStationName ( \"Краснодар-1\" )\r\n\t\tPoint1 ( -4549 14591 919.0742 0.9338 751.3620 0 )\r\n"
        "\t\tPoint2 ( -4549 14591 801.5150 0.9338 1011.0000 1 )\r\n\t)\r\n"
        "\tRoutePoint ( \r\n\t\tName ( \"Н Краснодар-2\" )\r\n\t\tPointType ( 1 )\r\n\t\tFlags ( 00000002 )\r\n"
        "\t\tStationName ( \"Краснодар-1\" )\r\n\t\tPoint1 ( -4547 14591 -1096.8704 0.9338 -825.6983 1 )\r\n\t)\r\n"
        ")\r\n"
        "RouteTrainRoutes ( 1 \r\n\tTrainRoute ( \r\n\t\tID ( 558 )\r\n\t\tName ( \"НМ4БП => Н Краснодар-2\" )\r\n"
        "\t\tFlags ( 0000000a )\r\n\t\tStationName ( \"Краснодар-1\" )\r\n\t\tStart ( \"4БП\" )\r\n"
        "\t\tEnd ( \"Н Краснодар-2\" )\r\n\t)\r\n)\r\n"
        "RouteTrainPaths ( 1 \r\n\tTrainPath ( \r\n\t\tRouteID ( 558 )\r\n\t\tPriority ( 1 )\r\n\t\tStart ( 00000002 )\r\n"
        "\t\tPoints ( 2 \r\n\t\t\tPoint ( -4548 14591 734.0760 0.9338 -826.0130 0 )\r\n"
        "\t\t\tPoint ( -4548 14591 545.0100 0.9338 -807.3250 1 )\r\n\t\t)\r\n\t)\r\n)\r\n"
        "SignalUnits ( 0 \r\n)";
    const auto routes = formats::parse_route_database(utf16_bytes(routes_text));
    check(routes.points.size() == 2 && routes.points[0].name == "4БП" && routes.points[0].type == 2 && routes.points[0].flags == 8 &&
              routes.points[0].point2 && routes.points[0].point2->value == 1 && std::abs(routes.points[0].point2->position.z - 1011.0) < 1e-6 &&
              routes.points[1].type == 1 && routes.points[1].flags == 2 && !routes.points[1].point2,
          "route points: name, type, flags, station, Point1 / Point2 with their flags");
    check(routes.routes.size() == 1 && routes.routes[0].id == 558 && routes.routes[0].flags == 0xA && routes.routes[0].start == "4БП" &&
              routes.routes[0].end == "Н Краснодар-2" && routes.routes[0].station == "Краснодар-1",
          "a station route: ID, flags, from, to");
    check(routes.paths.size() == 1 && routes.paths[0].route == 558 && routes.paths[0].priority == 1 && routes.paths[0].start == 2 &&
              routes.paths[0].junctions.size() == 2 && routes.paths[0].junctions[1].value == 1,
          "its path: the junctions with their branches");
    const auto kept = formats::parse_route_database(formats::write_route_database(utf16_bytes(routes_text), routes, error));
    check(kept.points.size() == 2 && kept.routes.size() == 1 && kept.paths.size() == 1, "and the save keeps them");
}

// Kuban as rts_server.exe plays it.
void content(const std::filesystem::path& root) {
    std::string error;
    // The server's own folder for the route database it saves.
    const auto data = std::filesystem::temp_directory_path() / "openrts_server_test";
    std::error_code fs_error;
    std::filesystem::remove_all(data, fs_error);
    auto route = server::ServerRoute::load(root, "kuban_rts", error, data);
    if (!route) {
        std::cout << "server content: Kuban_RTS not installed (" << error << "), skipped\n";
        return;
    }
    const auto& c = route->counts();
    // rts_server.exe's numbers were taken on the 2025 build's Kuban (its
    // TDB 1653 nodes). The 2026-11 build redrew its track: there the
    // counts are checked against the numbers its own files write, and the
    // snapshot against the route as read.
    const auto tdb = written_counts(root / "ROUTES" / "Kuban_RTS" / "Kuban_RTS.tdb");
    const bool recorded = c.nodes == 1653;
    std::cout << "server content: Kuban " << c.nodes << " nodes, " << c.items << " items, " << c.substations << " substations, "
              << c.sections << " sections, " << (route->signals() ? route->signals()->heads().size() : 0) << " signal heads; "
              << (recorded ? "the Kuban rts_server.exe was recorded on" : "not the Kuban rts_server.exe was recorded on: checked against its files")
              << '\n';
    if (recorded) {
        check(c.items == 4074 && c.substations == 3 && c.sections == 3,
              "Kuban's counts as rts_server.exe sent them (1653, 4074, 3, 3): " + std::to_string(c.nodes) + ", " + std::to_string(c.items) +
                  ", " + std::to_string(c.substations) + ", " + std::to_string(c.sections));
        check(route->signals() && route->signals()->heads().size() == 1951, "1951 signal heads, as the live snapshot");
    } else {
        check(c.nodes == tdb.nodes && c.items == tdb.items && c.substations > 0 && c.sections > 0,
              "Kuban's counts as its TDB writes them (" + std::to_string(tdb.nodes) + ", " + std::to_string(tdb.items) + "): " +
                  std::to_string(c.nodes) + ", " + std::to_string(c.items));
    }
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "kuban_rts";
    options.counts = c;
    options.consoles = true;
    server::GameServer game(rec, options, route->network(), route->signals());
    double now = 0.0;
    game.tick(now);
    game.connected(1, "127.0.0.1:1");
    game.received(1, P(Package::login), login(u"Alice"));
    take_reply(rec, 1);
    auto train = server::train_on_path(*route, "ED9M-0032 8 vag", "Краснодар-1 п.4 (платф) - Староминская п.3 (платф)", 101, error);
    check(train.has_value(), "an ED9M at a Kuban path's start: " + error);
    if (!train) return;
    check(train->records.size() == 8 && train->records[0].kind == 1 && train->records[0].mass > 10000.0f, "its cars' records");
    const auto id = game.add_train(std::move(*train), error);
    check(id.has_value() && game.assign(*id, "Alice", error), "placed and assigned: " + error);
    take(rec, 1);
    game.received(1, P(Package::snapshot), {});
    const auto read = net::read_snapshot(rec.out[1]);
    rec.out[1].clear();
    if (recorded) {
        check(read.ok() && read.snapshot.junctions.size() == 555 && read.snapshot.signals.size() == 1951, "the world: 555 junctions, 1951 heads");
    } else {
        check(read.ok() && read.snapshot.junctions.size() == tdb.junctions && route->signals()
                  && read.snapshot.signals.size() == route->signals()->heads().size(),
              "the world: every junction of the TDB (" + std::to_string(tdb.junctions) + ") and every signal head: " +
                  std::to_string(read.snapshot.junctions.size()) + ", " + std::to_string(read.snapshot.signals.size()));
    }
    for (int i = 0; i < 40; ++i) game.tick(now += 0.05);
    take(rec, 1);
    // The line (2026-11-29, RTS's console "Электроснабжение"): the route's
    // substations and electrosections; a section's source and a substation
    // switched go to the players (and into the snapshot); the players'
    // loads (0x4649) are kept and relayed to the consoles.
    if (route->electrification()) {
        game.set_electrification(route->electrification());
        const auto subs = game.power_substations();
        const auto sections = game.power_sections();
        check(!subs.empty() && !sections.empty() && subs.size() == c.substations && sections.size() == c.sections,
              "the line: every substation and electrosection of Kuban");
        game.connected(7, "127.0.0.1:7");
        game.received(7, P(Package::console_login), login(u"DSP"));
        take(rec, 7);
        const auto first = subs.front();
        game.received(1, P(Package::substation_load),
                      net::encode_substation_load({.substation = first.id, .phase = 1, .energy = 3.0e6f * 2.0f, .window = 2.0f}));
        const auto loaded = game.power_substations().front();
        check(loaded.load.size() == 1 && loaded.load[0].first == 1 && std::abs(loaded.load[0].second - 3.0e6f) < 1.0f,
              "a player's 0x4649: 3 MW on phase 1 of " + first.name);
        check(has(take(rec, 7), P(Package::substation_load)), "the load relayed to the console");
        std::string power_error;
        check(game.set_substation(first.id, true, 0.0f, power_error) && game.power_substations().front().off, "a substation switched off");
        const auto to_player = take(rec, 1);
        bool told = false;
        for (const auto& g : to_player)
            if (g.id == P(Package::substation))
                if (const auto s = net::decode_substation(g.body)) told = s->id == first.id && (s->flags & 1u) && s->voltage == first.file_voltage;
        check(told, "0x4646 to the player: off, the file's voltage");
        check(game.set_section_source(sections.front().id, -2, power_error), "an electrosection off: " + power_error);
        check(!game.set_section_source(sections.front().id, 99, power_error), "a source it has not refused");
        check(has(take(rec, 1), P(Package::section_source)), "0x4647 to the player");
        take(rec, 7);
        game.received(7, P(Package::snapshot), {});
        const auto again = net::read_snapshot(rec.out[7]);
        rec.out[7].clear();
        check(again.ok() && again.snapshot.substations.size() == 1 && again.snapshot.sections.size() == 1 &&
                  again.snapshot.sections.front().source == -2,
              "the snapshot has the line as set");
        check(game.set_substation(first.id, false, 0.0f, power_error) && game.set_section_source(sections.front().id, -1, power_error),
              "the line back as the route has it");
        take(rec, 1);
        take(rec, 7);
    }
    // The signals as rts_server.exe runs them: its units, their modes from
    // the route database; none open before a route.
    auto* signals = route->signals();
    std::size_t by_mode[3]{};
    std::size_t with_defaults = 0;
    for (std::uint32_t u = 0; u < signals->unit_count(); ++u) {
        ++by_mode[static_cast<int>(signals->unit_mode(u))];
        if (signals->defaults(u)) ++with_defaults;
    }
    std::cout << "server content: " << route->signal_modes() << '\n';
    {
        std::map<std::string, std::size_t> shown;
        for (std::uint32_t u = 0; u < signals->unit_count(); ++u) {
            if (signals->unit_mode(u) == simulation::UnitMode::automatic) ++shown[formats::to_string(signals->unit_aspect(u))];
        }
        std::cout << "server content: the automatic block units show";
        for (const auto& [aspect, count] : shown) std::cout << ' ' << aspect << " " << count;
        std::cout << '\n';
    }
    check(signals->dispatched() && signals->unit_count() > 1000 && by_mode[2] > 200 && by_mode[0] > 500 && by_mode[1] == 0,
          "Kuban's signal units: automatic block and manual from its route database, none open");
    check(with_defaults * 20 >= signals->unit_count() * 19, "nearly every unit has its SignalUnit");
    // As rts_server.exe matches them (0x449C68, 0x41F418): every SignalUnit
    // finds its unit (those at a place shared with the other direction by
    // their place moved 20 m, 0x402F80), so the modes are the file's.
    {
        std::size_t file_automatic = 0, file_open = 0;
        for (const auto& record : route->route_database().signal_units) {
            file_open += (record.flags & 2u) ? 1 : 0;
            file_automatic += !(record.flags & 2u) && (record.flags & 4u) ? 1 : 0;
        }
        std::cout << "server content: units " << by_mode[2] << " automatic, " << by_mode[1] << " open of the file's " << file_automatic << ", "
                  << file_open << "; " << with_defaults << " of " << signals->unit_count() << " with a SignalUnit\n";
        check(with_defaults == signals->unit_count() && with_defaults == route->route_database().signal_units.size(),
              "every SignalUnit on its unit, as rts_server.exe matches them");
        check(by_mode[2] == file_automatic && by_mode[1] == file_open, "the units' modes as the route database gives them");
    }
    // At the load a manual unit shows what its scripts give (rts_server.exe's
    // hold of DefaultAspect acts on the console's selected unit, none then):
    // no head dark, as the live capture's first snapshot; Kuban's
    // "-also" heads red at STOP_AND_PROCEED, not "No" at STOP.
    {
        std::size_t dark = 0, red_also = 0, also = 0;
        for (const auto& head : signals->heads()) {
            dark += head.draw_state < 0.0f ? 1 : 0;
            if (!head.type || head.type->name.find("-also") == std::string::npos) continue;
            const auto unit = signals->unit_of_item(head.track_item);
            if (!unit || signals->unit_mode(*unit) != simulation::UnitMode::manual) continue;
            ++also;
            red_also += head.aspect() == formats::SignalAspect::stop_and_proceed ? 1 : 0;
        }
        std::cout << "server content: at the load " << dark << " heads dark, " << red_also << " of " << also << " manual -also heads red\n";
        check(dark == 0, "no signal head dark at the load");
        check(also > 0 && red_also * 2 > also, "manual -also heads red at the load");
    }
    // A console: every unit's 0x4618 after its world (rts_server.exe 0x41733C).
    game.connected(2, "127.0.0.1:2");
    game.received(2, P(Package::console_login), login(u"DSP"));
    take_reply(rec, 2);
    game.received(2, P(Package::snapshot), {});
    {
        // The snapshot's frames nest; the 0x4618s follow it: 17-byte frames.
        std::size_t controls = 0;
        bool right = true;
        const auto& bytes = rec.out[2];
        const std::uint8_t header[] = {0x18, 0x46, 17, 0, 0, 0};
        for (std::size_t at = 0; at + 17 <= bytes.size(); ++at) {
            if (!std::equal(std::begin(header), std::end(header), bytes.begin() + static_cast<std::ptrdiff_t>(at))) continue;
            const auto c4618 = net::decode_signal_control(net::ByteView(bytes).subspan(at + 6, 11));
            right = right && c4618 && c4618->unit == controls &&
                    c4618->mode == static_cast<float>(static_cast<int>(signals->unit_mode(c4618->unit)));
            ++controls;
            at += 16;
        }
        rec.out[2].clear();
        check(controls == signals->unit_count() && right, "the console gets every unit's 0x4618 in order: " + std::to_string(controls));
    }
    // Its 0x4618: an automatic block unit held at STOP, its flag set; then
    // automatic block again.
    {
        std::uint32_t unit = 0;
        while (unit < signals->unit_count() && signals->unit_mode(unit) != simulation::UnitMode::automatic) ++unit;
        game.received(2, P(Package::signal_control), net::encode_signal_control({.unit = unit, .aspect = 0, .mode = 0.0f, .pinned = 1}));
        check(signals->unit_mode(unit) == simulation::UnitMode::manual && signals->unit_pinned(unit) &&
                  signals->unit_aspect(unit) == formats::SignalAspect::stop,
              "the console's 0x4618 holds a unit at STOP, the dispatcher's");
        for (int i = 0; i < 4; ++i) game.tick(now += 0.05);
        bool back = false;
        for (const auto& g : take(rec, 2)) {
            if (g.id != P(Package::signal_control)) continue;
            const auto c4618 = net::decode_signal_control(g.body);
            back = back || (c4618 && c4618->unit == unit && c4618->mode == 0.0f && c4618->pinned == 1 && c4618->aspect == 0);
        }
        check(back, "the consoles get it back (0x4618, mode 0, the flag)");
        game.received(2, P(Package::signal_control), net::encode_signal_control({.unit = unit, .aspect = 0, .mode = 2.0f, .pinned = 0}));
        check(signals->unit_mode(unit) == simulation::UnitMode::automatic, "0x4618 with mode 2: automatic block again");
        for (int i = 0; i < 4; ++i) game.tick(now += 0.05);
        game.received(2, P(Package::signal_control), net::encode_signal_control({.unit = 99999, .mode = 2.0f}));
        bool refused = false;
        for (const auto& g : take(rec, 2)) refused = refused || g.id == P(Package::console_reply);
        check(refused, "a unit the server has not: the console told");
        take(rec, 1);
    }
    // A signal under automatic block held at stop from the console.
    std::uint32_t item = 0;
    bool found = false;
    for (std::uint32_t u = 0; u < signals->unit_count() && !found; ++u) {
        if (signals->unit_mode(u) != simulation::UnitMode::automatic || signals->unit_heads(u).empty()) continue;
        item = signals->unit_items(u).front();
        found = true;
    }
    check(found, "a signal under automatic block");
    if (found) {
        check(game.set_signal(item, formats::SignalAspect::stop, error), "held at stop: " + error);
        for (int i = 0; i < 4; ++i) game.tick(now += 0.05);
        // The unit's first head of its lowest function with a STOP shows it,
        // its other heads go dark (0x40C714).
        const auto unit = signals->unit_of_item(item);
        check(unit && signals->unit_aspect(*unit) == formats::SignalAspect::stop && signals->unit_pinned(*unit),
              "the signal's unit at STOP, the dispatcher's");
        const auto& items = unit ? signals->unit_items(*unit) : std::vector<std::uint32_t>{};
        bool sent = false;
        for (const auto& g : take(rec, 1)) {
            if (g.id != P(Package::signal_head)) continue;
            const auto head = net::decode_signal_head(g.body);
            sent = sent || (head && std::find(items.begin(), items.end(), head->item) != items.end() && head->state == 0.0f && head->mode == 0.0f);
        }
        check(sent, "the players get it: 0x460C stop, mode 0 (manual)");
    }
    // A route from the console: to a named signal ahead, its junctions held.
    {
        std::string result;
        std::string reached;
        std::size_t tried = 0;
        for (const auto& [name, items] : route->signal_names()) {
            static_cast<void>(items);
            if (++tried > 400) break;
            if (game.set_route(*id, {route->signal_items(name)}, result)) {
                reached = name;
                break;
            }
        }
        check(!reached.empty(), "a route to some named signal: " + result);
        std::cout << "server content: route to " << reached << ": " << result << '\n';
        const auto held = game.route_junctions(*id);
        check(!held.empty(), "its junctions are held");
        // Its manual signals facing the train are open now (0x40918C).
        std::vector<std::uint32_t> opened;
        for (std::uint32_t u = 0; u < signals->unit_count(); ++u) {
            if (signals->unit_mode(u) == simulation::UnitMode::open) opened.push_back(u);
        }
        check(!opened.empty() && result.find(std::to_string(opened.size()) + " signals opened") != std::string::npos,
              "the route opened its signals (" + std::to_string(opened.size()) + ")");
        for (int i = 0; i < 20; ++i) game.tick(now += 0.05);
        std::size_t proceed = 0;
        for (const auto u : opened) {
            const auto aspect = signals->unit_aspect(u);
            if (aspect > formats::SignalAspect::stop_and_proceed) ++proceed;
            std::cout << "server content: opened " << game.signal_report(signals->unit_items(u).front()) << '\n';
        }
        check(proceed > 0, "an opened signal shows a proceed aspect");
        bool sent_open = false;
        for (int i = 0; i < 4; ++i) game.tick(now += 0.05);
        for (const auto& g : take(rec, 1)) {
            if (g.id != P(Package::signal_head)) continue;
            const auto head = net::decode_signal_head(g.body);
            sent_open = sent_open || (head && head->mode == 1.0f);
        }
        check(sent_open, "the players get them: 0x460C with mode 1 (open)");
        // A player cannot throw one of them.
        for (const auto n : held) {
            const auto* node = route->network().node(n);
            if (!node || node->branch_count() != 2) continue;
            const auto selected = route->network().junction(n)->selected;
            take(rec, 1);
            net::WireWriter w;
            w.u32(n - 1);
            w.u32(1 - selected);
            w.u8(0);
            game.received(1, P(Package::junction), w.data());
            check(route->network().junction(n)->selected == selected, "a junction on the route is refused to the player");
            const auto got = take(rec, 1);
            check(got.size() == 1 && got[0].id == P(Package::junction) && got[0].body[4] == selected, "who gets its state back");
            break;
        }
        // The map's request to the same end: previewed, set as a shunting
        // order (the train's signal mode SHUNT, its signals held), freed.
        const auto old_leg = game.route_leg(*id);
        check(game.cancel_route(*id, error) && game.route_junctions(*id).empty() && !game.cancel_route(*id, error), "the route freed once");
        bool closed = true;
        for (const auto u : opened) closed = closed && signals->unit_mode(u) == simulation::UnitMode::manual;
        check(closed, "cancelled: its signals closed (manual again)");
        {
            // Trains one after another (МЦД, 2026-11-29): a second train on
            // another track of the station, its route along the junctions as
            // they stand (the first's route set them) running into the
            // first's way. The first's route ended, the signals it opened
            // that the second's route runs through, the second short of them,
            // stay open for it; the rest close (rts_server.exe closes only
            // what is left of a route ahead of its train).
            std::string again;
            check(game.set_route(*id, {route->signal_items(reached)}, again), "the route set again: " + again);
            {
                // From another track, its way needing junctions the first's
                // route holds thrown another way: its route waits, seen with
                // its way (2026-11-29); cancelled, it waits no more.
                auto third = server::train_on_path(*route, "ED9M-0032 8 vag", "Краснодар-1 п.10 (груз) - Староминская п.6 (груз)", 103, error);
                const auto aside = third ? game.add_train(std::move(*third), error) : std::nullopt;
                std::string asked;
                if (aside && game.set_route(*aside, {route->signal_items(reached)}, asked) && asked.find("waits") != std::string::npos) {
                    const auto waiting = game.waiting_routes();
                    check(waiting.size() == 1 && waiting[0].train == *aside && !waiting[0].leg.spans.empty() && !waiting[0].why.empty(),
                          "a route through the first's junctions waits, seen with its way: " + asked);
                    check(game.cancel_route(*aside, error) && game.waiting_routes().empty(), "cancelled: it waits no more");
                } else {
                    std::cout << "server content: the route from the other track did not wait: " << asked << std::endl;
                }
                if (aside) game.remove_train(*aside, error);
            }
            if (const auto way = game.route_leg(*id); way && !opened.empty()) {
                // An opposing route (RS-9, 2026-11-29): a train at the far end
                // of the first's way, facing back, its route to the first's
                // first signal through the same junctions, set as the first
                // passes them but the other way: it waits.
                auto fourth = server::train_on_path(*route, "ED9M-0032 8 vag", "Краснодар-1 п.10 (груз) - Староминская п.6 (груз)", 104, error);
                const auto spare = fourth ? game.add_train(std::move(*fourth), error) : std::nullopt;
                std::uint32_t facing_back = 0;
                if (const auto at = way->at(way->length() - 100.0); spare && at) {
                    const auto moved = server::replace_train(game, *route, *spare, simulation::TrackLocation{at->node, at->offset, !at->forward},
                                                             std::nullopt, &facing_back);
                    std::cout << "server content: a train at the far end facing back: " << moved << std::endl;
                }
                std::vector<std::uint32_t> first_items;
                if (const auto items = signals->unit_items(opened.front()); !items.empty()) first_items = {items.front()};
                std::string asked;
                if (facing_back && !first_items.empty() && game.set_route(facing_back, {first_items}, asked)) {
                    check(asked.find("waits") != std::string::npos && asked.find("the other way") != std::string::npos,
                          "an opposing route through the first's junctions waits: " + asked);
                    game.cancel_route(facing_back, error);
                } else {
                    std::cout << "server content: no opposing route to try: " << asked << std::endl;
                }
                if (facing_back) game.remove_train(facing_back, error);
                else if (spare) game.remove_train(*spare, error);
            }
            auto second = server::train_on_path(*route, "ED9M-0032 8 vag", "Краснодар-1 п.10 (груз) - Староминская п.6 (груз)", 102, error);
            const auto behind = second ? game.add_train(std::move(*second), error) : std::nullopt;
            check(behind.has_value(), "a second train at the station: " + error);
            // Put on the first's way, its head 280 m past the first's (its cars behind it).
            std::uint32_t second_id = behind.value_or(0);
            if (const auto way = game.route_leg(*id); behind && way) {
                if (const auto at = way->at(280.0)) {
                    const auto moved = server::replace_train(game, *route, *behind, *at, std::nullopt, &second_id);
                    std::cout << "server content: the second train moved onto the first's way: " << moved << std::endl;
                }
            }
            // The track sections (2026-12-03): the first's way to its end now
            // has the second's cars on it. A train route there is refused; a
            // shunting order ends 5 m short of them when they stand in the
            // section it ends in, else it is refused too.
            if (const auto way = game.route_leg(*id); behind && second_id != 0 && way && !way->spans.empty()) {
                const auto& last = way->spans.back();
                server::GameServer::RouteRequest req;
                req.end = simulation::TrackLocation{last.node, last.to, last.forward};
                const auto train_way = game.preview_route(*id, req);
                req.shunting = true;
                const auto shunt_way = game.preview_route(*id, req);
                std::cout << "server content: the first's way with the second on it: train route "
                          << (train_way.ok ? "shown" : train_way.error) << "; shunting "
                          << (shunt_way.ok ? std::to_string(shunt_way.leg.length()) + " m" : shunt_way.error) << std::endl;
                check(!train_way.ok, "a train route onto the second's cars refused");
                check(!shunt_way.ok || shunt_way.leg.length() < 280.0, "a shunting order short of them or refused");
            }
            if (behind && second_id != 0) {
                const auto behind_id = second_id;
                const auto* const behind = &behind_id;
                // Following the first on its way: its route through the first's
                // junctions, in place and passed the same way, is set at once
                // (they share them; RS-9, 2026-11-29); the route laid next
                // replaces it.
                std::string asked;
                check(game.set_route(*behind, {route->signal_items(reached)}, asked) && asked.find("waits") == std::string::npos &&
                          game.waiting_routes().empty(),
                      "a following train's route through the first's junctions is set at once: " + asked);
                std::string laid;
                check(game.lay_route(*behind, 6000.0, false, laid), "the second train's route: " + laid);
                check(game.waiting_routes().empty(), "its waiting route dropped by the route laid");
                const auto leg = game.route_leg(*behind);
                check(game.cancel_route(*id, error), "the first's route cancelled: " + error);
                std::size_t on_second = 0;
                bool right = leg.has_value();
                for (const auto u : opened) {
                    bool on = false;
                    for (const auto h : signals->unit_heads(u)) {
                        const auto& head = signals->heads()[h];
                        std::size_t span = 0;
                        const auto at = head.placed && leg ? leg->locate(head.node, head.offset, 0, &span) : std::nullopt;
                        on = on || (at && span < leg->spans.size() && leg->spans[span].forward == head.forward);
                    }
                    on_second += on ? 1 : 0;
                    right = right && (signals->unit_mode(u) == simulation::UnitMode::open) == on;
                }
                std::cout << "server content: the first's route cancelled, " << on_second << " of its " << opened.size()
                          << " signals on the second's route" << std::endl;
                check(right, "open after the first's route: exactly those on the second's route");
                check(game.cancel_route(*behind, error), "the second's route cancelled: " + error);
                bool shut = true;
                for (const auto u : opened) shut = shut && signals->unit_mode(u) == simulation::UnitMode::manual;
                check(shut, "and then all closed");
                check(game.remove_train(*behind, error), "the second train removed: " + error);
            }
            game.cancel_route(*id, error);
        }
        take(rec, 1);
        check(old_leg.has_value() && !old_leg->spans.empty(), "the signal route's leg for the map's request");
        if (old_leg && !old_leg->spans.empty()) {
            const auto& last = old_leg->spans.back();
            server::GameServer::RouteRequest request;
            request.end = simulation::TrackLocation{last.node, last.to, last.forward};
            const auto preview = game.preview_route(*id, request);
            check(preview.ok && std::abs(preview.leg.length() - old_leg->length()) < 50.0,
                  "the map's request previewed (" + std::to_string(preview.ok ? preview.leg.length() : -1.0) + " m of " +
                      std::to_string(old_leg->length()) + "): " + preview.error);
            check(game.route_junctions(*id).empty(), "a preview sets nothing");
            // A facing junction's other branch chosen: another way, or none.
            for (const auto& j : preview.leg.junctions) {
                const auto* node = route->network().node(j.junction);
                if (!j.facing || !node || node->branch_count() < 2) continue;
                auto other = request;
                other.branches[j.junction] = 1 - (j.branch % 2);
                const auto changed = game.preview_route(*id, other);
                bool takes = false;
                for (const auto& k : changed.leg.junctions) takes = takes || (k.junction == j.junction && k.branch == other.branches[j.junction]);
                check(!changed.ok || takes, "a chosen branch is taken (or no way)");
                break;
            }
            request.shunting = true;
            std::string result;
            const bool shunting_set = game.set_requested_route(*id, request, result);
            check(shunting_set && result.find("shunting order") != std::string::npos, "set as a shunting order: " + result);
            check(game.route_request(*id).has_value() && game.route_request(*id)->shunting, "its request kept for editing");
            const auto sim_train = game.train_sim_id(*id);
            check(sim_train && signals->train_settings(*sim_train).mode == simulation::SignalMode::shunt, "the train's signal mode SHUNT");
            check(game.cancel_route(*id, error), "the shunting order freed");
            check(!sim_train || signals->train_settings(*sim_train).mode == simulation::SignalMode::normal, "back to NORMAL");
            // The train standing at its start: it can stop short of all of
            // them, none held (approach locking only for a train that could
            // still run onto them, 2026-12-06).
            check(game.releasing_routes().empty(), "the shunting order's junctions free, the train standing");
            take(rec, 1);
            // A route without a train (2026-12-03, the ДСП console's step
            // 4а): from the first main signal on the ED9M's way ahead of it
            // to that way's end. Cancelled with the ED9M on its approach, its
            // junctions stay held for it; set again, a train put onto its
            // way takes it, and its going frees it.
            std::optional<simulation::TrackLocation> start;
            double start_at = 0.0;
            for (const auto& head : signals->heads()) {
                if (!head.placed || !head.type || head.type->function != formats::SignalFunction::normal) continue;
                std::size_t span = 0;
                const auto at = old_leg->locate(head.node, head.offset, 0, &span);
                if (!at || *at < 30.0 || *at > old_leg->length() - 50.0 || old_leg->spans[span].forward != head.forward) continue;
                if (!start || *at < start_at) {
                    start = simulation::TrackLocation{head.node, head.offset, head.forward};
                    start_at = *at;
                }
            }
            check(start.has_value(), "a main signal on the ED9M's way ahead of it");
            if (start) {
                server::GameServer::RouteRequest free;
                free.from = start;
                free.end = request.end;
                const auto shown = game.preview_route(0, free);
                check(shown.ok && shown.leg.length() > 10.0, "a route without a train shown from the signal: " + shown.error);
                std::string said;
                const auto number = game.set_free_route(free, said, shown.ok ? &shown.leg : nullptr);
                std::cout << "server content: route without a train from " << static_cast<int>(start_at) << " m on the ED9M's way: " << said << std::endl;
                check(number.has_value() && said.find("no train") != std::string::npos, "set: " + said);
                auto list = game.free_routes();
                check(list.size() == 1 && list[0].train == 0 && list[0].label.rfind("No. ", 0) == 0, "listed, no train yet");
                // Another way through its junctions the other way: refused.
                if (number) {
                    check(game.cancel_free_route(*number, said) && said.find("its junctions free") != std::string::npos,
                          "cancelled with the ED9M standing on its approach: " + said);
                    check(game.releasing_routes().empty() && game.free_routes().empty(), "nothing held for a train standing");
                }
                const auto again = game.set_free_route(free, said);
                check(again.has_value(), "set again: " + said);
                // A train put onto its way, its head 120 m past the signal,
                // its cars behind: it takes it.
                auto other = server::train_on_path(*route, "ED9M-0032 8 vag", "Краснодар-1 п.10 (груз) - Староминская п.6 (груз)", 103, error);
                const auto added = other ? game.add_train(std::move(*other), error) : std::nullopt;
                std::uint32_t taker = added.value_or(0);
                if (added && shown.ok) {
                    if (const auto at = shown.leg.at((std::min)(120.0, shown.leg.length() - 1.0)))
                        std::cout << "server content: a train put onto the route: " << server::replace_train(game, *route, *added, *at, std::nullopt, &taker)
                                  << std::endl;
                }
                game.tick(now += 0.05);
                list = game.free_routes();
                check(list.size() == 1 && taker != 0 && list[0].train == taker, "the train put onto its way takes it");
                if (taker) check(game.remove_train(taker, error), "that train removed: " + error);
                game.tick(now += 0.05);
                check(game.free_routes().empty(), "its train gone: the route freed");
                take(rec, 1);
            }
        }
    }
    // Station routes (RoutePoints, TrainRoutes, TrainPaths) and the
    // dispatcher's segments of a train's route.
    {
        const auto& station_routes = route->station_routes();
        std::size_t both = 0, laid = 0;
        for (const auto& p : station_routes.paths()) {
            laid += (p.forward || p.backward) ? 1 : 0;
            both += (p.forward && p.backward) ? 1 : 0;
        }
        std::cout << "server content: " << station_routes.summary() << ", " << both << " both ways\n";
        check(station_routes.points().size() > 150 && station_routes.routes().size() > 700 && laid * 100 >= station_routes.paths().size() * 95,
              "Kuban's station routes laid on the track");
        game.set_station_routes(&station_routes);
        take(rec, 2);
        // The routes the ED9M can take ("Собрать маршрут"): from its head
        // the way it faces, then on from the end of one of them, and on.
        {
            const auto head = game.train_end(*id, false);
            check(head.has_value(), "the ED9M's head on the track");
            auto from = head;
            std::string chain;
            for (int step = 0; step < 4 && from; ++step) {
                const auto choices = station_routes.available(route->network(), *from, 60000.0, 300.0);
                std::cout << "server content: available " << step << ":";
                for (std::size_t k = 0; k < choices.size() && k < 8; ++k) {
                    const auto& r = station_routes.routes()[choices[k].route];
                    std::cout << " [" << r.data->id << " " << r.data->station << ": " << r.data->name << (choices[k].reverse ? " back" : "") << " @"
                              << static_cast<int>(choices[k].distance) << "]";
                }
                std::cout << " (" << choices.size() << ")\n";
                if (step == 0) {
                    check(std::any_of(choices.begin(), choices.end(),
                                      [&](const auto& c) { return station_routes.routes()[c.route].data->start == "4БП" && !c.reverse; }),
                          "routes from the ED9M's track (4БП) available from its head");
                }
                if (choices.empty()) break;
                // On along the one leading onto a stretch when there is one.
                const server::StationRoutes::Choice* pick = &choices.front();
                for (const auto& choice : choices) {
                    const auto& candidate = station_routes.routes()[choice.route];
                    const auto last = choice.reverse ? candidate.start : candidate.end;
                    if (last && (station_routes.points()[*last].data->flags & server::point_flag::stretch)) pick = &choice;
                }
                const auto& r = station_routes.routes()[pick->route];
                chain += (chain.empty() ? "" : " -> ") + r.data->station + ": " + r.data->name;
                const auto* leg = station_routes.leg_of(r, pick->reverse);
                from = leg ? leg->at(leg->length()) : std::nullopt;
            }
            std::cout << "server content: chain " << chain << "\n";
            check(chain.find(" -> ") != std::string::npos, "routes chained on from one's end");
        }
        // The first of Краснодар-1's routes from the ED9M's track that is set.
        std::uint32_t first = 0, first_route = 0;
        for (const auto& r : station_routes.routes()) {
            if (r.data->station != "Краснодар-1" || r.data->start != "4БП") continue;
            const auto made = game.add_segment({.train = *id, .route = r.data->id}, error);
            if (!made) continue;
            for (int i = 0; i < 6; ++i) game.tick(now += 0.05);
            const auto list = game.segments();
            if (!list.empty() && list.back().state == 1) {
                first = *made;
                first_route = r.data->id;
                break;
            }
            check(game.cancel_segment(*made, error), "a segment not set cancelled: " + error);
        }
        check(first != 0, "a segment from the ED9M's track is set");
        if (first) {
            const auto list = game.segments();
            const auto& s = list.back();
            std::cout << "server content: segment " << s.id << ": " << s.route << " " << s.name << ", " << s.thrown << " of " << s.junctions
                      << " junctions, " << static_cast<int>(s.length) << " m\n";
            check(s.thrown == s.junctions && !game.route_junctions(*id).empty(), "its junctions set and the train's route holding them");
            const auto* r = station_routes.route(first_route);
            const auto* path = r ? station_routes.path_of(*r, false) : nullptr;
            bool at_branches = path != nullptr;
            for (const auto& [node, branch] : path ? path->junctions : std::vector<std::pair<std::uint32_t, std::uint32_t>>{}) {
                at_branches = at_branches && route->network().junction(node)->selected == branch;
            }
            check(at_branches, "every junction of its path at its branch");
            std::size_t open = 0;
            for (std::uint32_t u = 0; u < signals->unit_count(); ++u) open += signals->unit_mode(u) == simulation::UnitMode::open ? 1 : 0;
            check(open > 0, "the route opened its signals: " + std::to_string(open));
            bool told = false, state = false;
            for (const auto& g : take(rec, 2)) {
                told = told || g.id == P(Package::route_segment);
                if (g.id == P(Package::route_segment_state)) {
                    const auto st = net::decode_route_segment_state(g.body);
                    state = state || (st && st->id == first && st->state == 1);
                }
            }
            check(told && state, "the console gets its 0x450B and 0x450E (state 1)");
            // The next one from where it ends; one from elsewhere refused.
            const auto& end_name = r->data->end;
            std::optional<std::uint32_t> next;
            for (const auto& other : station_routes.routes()) {
                if (other.data->station != r->data->station || other.data->start != end_name) continue;
                next = game.add_segment({.train = *id, .route = other.data->id}, error);
                if (next) break;
            }
            std::cout << "server content: the next segment from " << end_name << ": " << (next ? "queued" : error) << '\n';
            std::optional<std::uint32_t> wrong;
            for (const auto& other : station_routes.routes()) {
                if (other.data->station == r->data->station) continue;
                wrong = game.add_segment({.train = *id, .route = other.data->id}, error);
                break;
            }
            check(!wrong && error.find("no way") != std::string::npos, "a segment elsewhere refused: " + error);
            // A console's own (0x450B), then its cancel (0x450D).
            const auto& any = station_routes.routes().front();
            net::RouteSegment asked{.id = 0xFF000001u, .train = *id, .route = any.data->id, .station = net::from_utf8(any.data->station)};
            const auto& start_place = station_routes.points()[*any.start].data->point1.position;
            asked.tile_x = static_cast<std::int16_t>(start_place.tile_x);
            asked.tile_z = static_cast<std::int16_t>(start_place.tile_z);
            game.received(2, P(Package::route_segment), net::encode_route_segment(asked));
            bool replied = false;
            for (const auto& g : take(rec, 2)) {
                if (g.id != P(Package::route_segment_reply)) continue;
                const auto reply = net::decode_route_segment_reply(g.body);
                replied = reply && reply->request == 0xFF000001u;
                if (replied && reply->ok) game.cancel_segment(reply->id, error);
            }
            check(replied, "the console's 0x450B answered with 0x450C");
            asked.tile_x = static_cast<std::int16_t>(asked.tile_x + 1);
            game.received(2, P(Package::route_segment), net::encode_route_segment(asked));
            bool refused = false;
            for (const auto& g : take(rec, 2)) {
                if (g.id != P(Package::route_segment_reply)) continue;
                const auto reply = net::decode_route_segment_reply(g.body);
                refused = reply && !reply->ok && !reply->text.empty();
            }
            check(refused, "one of another route database (its start's tile) refused");
            // Cancelled: the train's route goes, its signals close.
            if (next) check(game.cancel_segment(*next, error), "the next one cancelled: " + error);
            {
                net::WireWriter w;
                w.u32(first);
                game.received(2, P(Package::route_segment_cancel), w.data());
            }
            check(game.segments().empty() && game.route_junctions(*id).empty(), "the console's 0x450D: the segment and the train's route gone");
            std::size_t still_open = 0;
            for (std::uint32_t u = 0; u < signals->unit_count(); ++u) still_open += signals->unit_mode(u) == simulation::UnitMode::open ? 1 : 0;
            check(still_open == 0, "its signals closed");
        }
        take(rec, 1);
        take(rec, 2);
    }
    // The console's signal actions on a manual unit: open, automatic block,
    // close (STOP_AND_PROCEED, as rts_server.exe's menu), its defaults.
    {
        std::uint32_t manual_item = 0;
        for (std::uint32_t u = 0; u < signals->unit_count() && !manual_item; ++u) {
            const auto value = signals->defaults(u);
            if (value && value->mode == simulation::UnitMode::manual && !signals->unit_heads(u).empty()) manual_item = signals->unit_items(u).front();
        }
        check(manual_item != 0, "a manual signal");
        const auto unit = *signals->unit_of_item(manual_item);
        check(game.control_signal(manual_item, server::GameServer::SignalAction::open, error) && signals->unit_mode(unit) == simulation::UnitMode::open,
              "opened: " + game.signal_report(manual_item));
        check(game.control_signal(manual_item, server::GameServer::SignalAction::automatic, error) &&
                  signals->unit_mode(unit) == simulation::UnitMode::automatic,
              "automatic block: " + game.signal_report(manual_item));
        check(game.control_signal(manual_item, server::GameServer::SignalAction::close, error) && signals->unit_mode(unit) == simulation::UnitMode::manual &&
                  signals->unit_aspect(unit) == formats::SignalAspect::stop_and_proceed,
              "closed: " + game.signal_report(manual_item));
        check(game.control_signal(manual_item, server::GameServer::SignalAction::defaults, error) &&
                  signals->unit_mode(unit) == simulation::UnitMode::manual && !signals->unit_pinned(unit),
              "back to its defaults: " + game.signal_report(manual_item));
        std::cout << "server content: " << game.signal_report(manual_item) << '\n';
        std::size_t count = 0;
        const auto* type = signals->heads()[signals->unit_heads(unit).front()].type;
        check(type && game.set_signal_type_mode(type->name, simulation::UnitMode::automatic, count, error) && count > 0 &&
                  signals->unit_mode(unit) == simulation::UnitMode::automatic,
              "a whole type under automatic block: " + std::to_string(count) + " " + error);
        check(game.restore_signal_defaults(error) && signals->unit_mode(unit) == simulation::UnitMode::manual, "every signal back to its defaults");
        take(rec, 1);
    }
    // The console's consist by its cars, at a place of the track.
    {
        net::ConsolePlace place;
        place.consist = u"ED9M (the console's)";
        for (const auto* name : {"mdd_ed9m-0032_g", "mdd_ed9m-0032_m", "mdd_ed9m-0032_p"}) {
            place.cars.push_back({.folder = u"mdd_ed9m-0032", .name = net::from_utf8(name), .engine = true}); // all .eng
        }
        // At a place well along a long node, away from the trains.
        std::uint32_t node = 0;
        for (auto n = static_cast<std::uint32_t>(route->network().node_count() - 1); n > 0 && !node; --n) {
            const auto* candidate = route->network().node(n);
            if (candidate && candidate->kind == formats::TrackNodeKind::vector && candidate->length > 400.0) node = n;
        }
        place.node = node;
        place.offset = 300.0;
        const auto answer = server::place_cars(game, *route, place);
        check(answer.rfind("train ", 0) == 0, "the cars placed: " + answer);
        bool standing = false;
        for (const auto& t : game.trains()) standing = standing || (t.cars == 3 && t.kind == 0 && t.owner.empty());
        check(standing, "a STATIC train of three cars, nobody's");
        const auto again = server::place_cars(game, *route, place);
        check(again.find("occupied") != std::string::npos, "not placed again where it stands: " + again);
        take(rec, 1);
    }
    // A junction thrown from the console.
    std::uint32_t junction = 0;
    for (std::uint32_t n = 1; n < route->network().node_count() && !junction; ++n) {
        const auto* node = route->network().node(n);
        if (node && node->kind == formats::TrackNodeKind::junction && node->branch_count() == 2 && !route->network().junction(n)->occupied) junction = n;
    }
    const auto before = route->network().junction(junction)->selected;
    check(junction && game.set_junction(junction, 1 - before, std::nullopt, error), "a junction thrown: " + error);
    bool thrown = false;
    for (const auto& g : take(rec, 1)) {
        if (g.id != P(Package::junction)) continue;
        const auto j = net::decode_junction(g.body);
        thrown = thrown || (j && j->node() == junction && j->branch == 1 - before);
    }
    check(thrown, "the players get it");

    // "Задать как умолчания", a type shown as normal, "save all" into the
    // server's folder, and a server loading it again.
    {
        std::uint32_t unit = 0;
        while (unit < signals->unit_count() && signals->unit_mode(unit) != simulation::UnitMode::manual) ++unit;
        const auto unit_item = signals->unit_items(unit).front();
        const auto* type = signals->heads()[signals->unit_heads(unit).front()].type;
        std::size_t count = 0;
        check(type && game.set_signal_type_shown(type->name, true, count, error) && count > 0 && signals->shown_as_normal(*type),
              "a type shown as normal: " + std::to_string(count) + " signals");
        check(game.control_signal(unit_item, server::GameServer::SignalAction::automatic, error) && game.set_signal_defaults(error) &&
                  signals->defaults(unit)->mode == simulation::UnitMode::automatic,
              "set as defaults: the unit's default is automatic block now");
        std::string result;
        check(route->save_signal_defaults(result) && std::filesystem::is_regular_file(route->saved_database_path()), "saved: " + result);
        std::cout << "server content: " << result << '\n';
        check(route->saved_database_path().string().find(data.string()) == 0, "into the server's folder, not the installation");
        std::ifstream input(route->saved_database_path(), std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        const auto text = utf8_of(bytes);
        check(text.find("RoutePoints ( 182") != std::string::npos || text.find("RoutePoints") != std::string::npos,
              "its RoutePoints kept");
        auto again = server::ServerRoute::load(root, "kuban_rts", error, data);
        check(again && again->signals() && again->signals()->unit_count() == signals->unit_count(), "the route loaded again: " + error);
        if (again && again->signals()) {
            const auto* s2 = again->signals();
            check(s2->unit_mode(unit) == simulation::UnitMode::automatic && s2->defaults(unit)->mode == simulation::UnitMode::automatic,
                  "the saved default read back: automatic block");
            check(s2->shown_as_normal(*type), "the type still shown as normal");
            if (again->signal_names() != route->signal_names()) {
                std::cout << "server content: names " << route->signal_names().size() << " then " << again->signal_names().size() << ':';
                std::size_t shown = 0;
                for (const auto& entry : route->signal_names()) {
                    if (std::find(again->signal_names().begin(), again->signal_names().end(), entry) != again->signal_names().end()) continue;
                    if (++shown > 6) break;
                    std::cout << " lost " << entry.first << "@" << entry.second;
                }
                shown = 0;
                for (const auto& entry : again->signal_names()) {
                    if (std::find(route->signal_names().begin(), route->signal_names().end(), entry) != route->signal_names().end()) continue;
                    if (++shown > 6) break;
                    std::cout << " new " << entry.first << "@" << entry.second;
                }
                std::cout << std::endl;
            }
            // One name per unit, as rts_server.exe writes them: a unit two
            // old SignalUnits named keeps one.
            check(again->signal_names().size() * 100 >= route->signal_names().size() * 99, "the names kept (one per unit)");
            std::size_t same = 0;
            for (std::uint32_t u = 0; u < s2->unit_count(); ++u) same += s2->unit_mode(u) == signals->unit_mode(u) ? 1 : 0;
            std::cout << "server content: loaded again, " << same << " of " << s2->unit_count() << " units in the same mode\n";
        }
        std::filesystem::remove_all(data, fs_error);
    }
}

// The running server as the program and its window have it: the route
// loaded, the port open, console lines, trains and segments on its map.
void session(const std::filesystem::path& root) {
    std::string error;
    std::vector<std::string> lines;
    const auto data = std::filesystem::temp_directory_path() / "openrts_server_session_test";
    check(!server::ServerSession::start({.root = root, .route = "no such route", .data = data, .port = 0, .local = true}, error, lines) &&
              !error.empty(),
          "a session refuses a route that is not there");
    error.clear();
    lines.clear();
    auto s = server::ServerSession::start({.root = root, .route = "Kuban_RTS", .data = data, .port = 0, .local = true}, error, lines);
    if (!s) {
        std::cout << "server session: Kuban_RTS not started (" << error << "), skipped\n";
        return;
    }
    check(s->port() != 0, "a session listens on a free port");
    check(!lines.empty() && lines.back().starts_with("listening on port"), "a session tells its port last");
    bool quit = false;
    const auto added = s->command("add \"ED9M-0032 8 vag\" \"Краснодар-1 п.4 (платф) - Староминская п.3 (платф)\"", quit);
    check(added.find("stands at the start") != std::string::npos && !quit, "a session takes console lines");
    double now = 0.0;
    for (int i = 0; i < 4; ++i) s->step(now += 0.05);
    const auto trains = s->game().trains();
    check(trains.size() == 1 && !s->game().train_cars(trains.front().id).empty(), "a session's train has its cars on the map");
    check(s->game().train_cars(99).empty() && !s->game().route_leg(99), "no cars or route for a train that is not there");
    // "Собрать маршрут" at the console: what the train can take next.
    const auto next = s->command("next " + std::to_string(trains.front().id), quit);
    check(next.find("552  Краснодар-1: НМ4БП => Н1") != std::string::npos && next.find("from the train") != std::string::npos,
          "next lists the routes from the train's head");
    // Not a number: an answer, not the end of the server (std::stoul threw
    // through every caller before; review of 2026-11-29).
    check(s->command("next abc", quit).rfind("usage", 0) == 0 && s->command("next 99999999999999", quit).rfind("usage", 0) == 0,
          "next with a bad train number answers with its usage");
    // The same for a remote console (console_next_reply), through its codec.
    {
        const auto listed = net::decode_console_next(net::encode_console_next(s->game().next_routes(trains.front().id, false)));
        bool has = false, ranked = true;
        int rank = 0;
        for (const auto& c : listed ? listed->routes : std::vector<net::ConsoleRouteChoice>{}) {
            has = has || (c.route == 552 && c.station == u"Краснодар-1" && c.name == u"НМ4БП => Н1");
            const int here = c.wrong_way ? 2 : c.main_track ? 0 : 1;
            ranked = ranked && here >= rank;
            rank = here;
        }
        check(listed && listed->found && listed->after == 0 && has && ranked,
              "console_next: the routes from the train's head, main tracks first, onto a wrong track last");
        check(!s->game().next_routes(99, false).found, "console_next: a train that is not there");
    }
    const auto segment = s->command("segment " + std::to_string(trains.front().id) + " 552", quit);
    {
        const auto listed = s->game().next_routes(trains.front().id, false);
        check(listed.found && listed.after != 0 && listed.after_name == u"НМ4БП => Н1", "console_next: from the end of the train's segment");
    }
    const auto after = s->command("next " + std::to_string(trains.front().id), quit);
    check(after.find("from the end of segment") != std::string::npos && after.find("Краснодар-1: ") != std::string::npos,
          "next goes on from the end of the train's last segment");
    for (int i = 0; i < 10; ++i) s->step(now += 0.05);
    const auto leg = s->game().route_leg(trains.front().id);
    check(leg && leg->length() > 900.0, "a segment's route leg is there for the map (" + segment + ")");
    // A route laid to a place: ahead of the train's head, not behind it.
    std::string result;
    const auto cars = s->game().train_cars(trains.front().id);
    if (const auto front = s->route().network().locate(cars.front().front, 1.0)) {
        (void)s->command("segment cancel 1", quit);
        for (int i = 0; i < 4; ++i) s->step(now += 0.05);
        const simulation::TrackLocation behind{front->node, front->offset, true};
        const bool one = s->game().lay_route_to(trains.front().id, behind, false, result);
        const bool two = s->game().lay_route_to(trains.front().id, simulation::TrackLocation{front->node, front->offset, false}, false, result);
        check(!one && !two, "no route to the place the head stands on (" + result + ")");
    }
    // A placement (docs/server.md, "Placements"): every train saved with its
    // number, name, notes, kind and state; cleared; put back where it stood.
    {
        (void)s->command("segment cancel 1", quit);
        const auto id = s->game().trains().front().id;
        std::string form_error;
        check(s->game().set_number(id, 2401, form_error) && s->game().set_names(id, u"Электричка", u"до Тимашевской", form_error), "named: " + form_error);
        const auto before = s->game().standing_trains();
        const auto saved = s->command("placement save тест 1", quit);
        check(saved.find("1 trains") != std::string::npos, "placement save: " + saved);
        const auto listed = s->command("placement list", quit);
        check(listed.rfind("placements:", 0) == 0 && listed.find("тест 1") == std::string::npos && listed.find("тест") != std::string::npos,
              "placement list: " + listed);
        (void)s->command("placement save \"тест 1\"", quit);
        check(s->command("placement clear", quit) == "1 trains removed" && s->game().trains().empty(), "placement clear");
        const auto put = s->command("placement load \"тест 1\"", quit);
        check(put.find("1 of 1 trains put") != std::string::npos, "placement load: " + put);
        const auto back_trains = s->game().standing_trains();
        check(back_trains.size() == 1 && before.size() == 1, "one train back");
        if (back_trains.size() == 1 && before.size() == 1) {
            const auto& a = before.front();
            const auto& b = back_trains.front();
            check(b.number == 2401 && b.name == u"Электричка" && b.notes == u"до Тимашевской" && b.kind == a.kind && b.state == a.state &&
                      b.cars.size() == a.cars.size() && b.node == a.node && std::abs(b.offset - a.offset) < 0.5 && b.forward == a.forward,
                  "the train back as it stood: its number, names, kind, state, cars and place");
        }
        // The same file as a console reads it (placement get).
        const auto text = s->command("placement get \"тест 1\"", quit);
        std::string read_error;
        const auto trains_read = net::read_placement(text, read_error);
        check(read_error.empty() && trains_read.size() == 1 && trains_read.front().notes == u"до Тимашевской", "placement get: the file");
        check(net::place_of(trains_read.front()).cars.size() == before.front().cars.size(), "a console's place of it");

        // A standing train put again (2026-11-21): chocks under both ends,
        // then 60 m further along its node; its number, names and cars kept.
        const auto first = s->game().standing_trains().front();
        const auto chocked = s->command("chocks " + std::to_string(first.id) + " both", quit);
        const auto after_chocks = s->game().standing_trains();
        check(after_chocks.size() == 1 && train_chocks(s->game(), after_chocks.front().id) == 3 && after_chocks.front().number == 2401 &&
                  after_chocks.front().name == u"Электричка" && after_chocks.front().node == first.node &&
                  std::abs(after_chocks.front().offset - first.offset) < 0.5,
              "chocks both: put again where it stood with them (" + chocked + ")");
        if (!after_chocks.empty()) {
            const auto& c = after_chocks.front();
            check((c.cars.front().flags & 0x100u) && (c.cars.back().flags & 0x200u), "the chocks in its records (0x100 at the head, 0x200 at the tail)");
            const auto* node = s->route().network().node(c.node);
            const double to = c.offset > 200.0 ? c.offset - 60.0 : c.offset + 60.0;
            char line[96];
            std::snprintf(line, sizeof line, "move %u %u %.3f %d", c.id, c.node, to, c.forward ? 1 : 0);
            const auto moved = s->command(line, quit);
            const auto after_move = s->game().standing_trains();
            check(node && after_move.size() == 1 && after_move.front().node == c.node && std::abs(after_move.front().offset - to) < 0.5 &&
                      after_move.front().number == 2401 && after_move.front().notes == u"до Тимашевской" && train_chocks(s->game(), after_move.front().id) == 3,
                  "move: there, its number, notes and chocks kept (" + moved + ")");
            const auto refused = s->command("move " + std::to_string(after_move.front().id) + " " + std::to_string(c.node) + " 999999 1", quit);
            check(refused.rfind("error", 0) == 0 && s->game().standing_trains().size() == 1, "move off the track: refused, the train kept (" + refused + ")");
            (void)s->command("chocks " + std::to_string(s->game().standing_trains().front().id) + " none", quit);
            check(train_chocks(s->game(), s->game().standing_trains().front().id) == 0, "chocks none");
        }

        // Includes: "станция" holds nothing of its own and includes "тест 1"
        // and itself (a loop, not put twice); loading it puts that train.
        (void)s->command("placement clear", quit);
        check(placement_file_write(s->route(), "станция", net::Placement{.route = s->route().folder()}).empty(), "an empty placement written");
        const auto included = s->command("placement include станция \"тест 1\"", quit);
        check(included.find("includes") != std::string::npos, "placement include: " + included);
        check(s->command("placement include станция станция", quit).rfind("error", 0) == 0, "a placement cannot include itself");
        const auto station_text = s->command("placement get станция", quit);
        std::string station_error;
        const auto station = net::parse_placement(station_text, station_error);
        check(station_error.empty() && station.includes.size() == 1 && station.trains.size() == 1 && station.trains.front().from == "тест 1",
              "placement get: the includes and their trains marked");
        const auto station_put = s->command("placement load станция", quit);
        check(station_put.find("1 of 1 trains put") != std::string::npos && s->game().standing_trains().size() == 1, "placement load: its includes put (" + station_put + ")");
        check(s->command("placement exclude станция \"тест 1\"", quit).find("no more") != std::string::npos, "placement exclude");

        // A console's upload in parts (placement_upload_commands): a big
        // one, 40 copies of the train, several parts, written as it came.
        auto big = station;
        big.includes.clear();
        for (int k = 0; k < 40; ++k) {
            auto copy = station.trains.front();
            copy.from.clear();
            copy.number = 3000 + static_cast<std::uint32_t>(k);
            big.trains.push_back(copy);
        }
        const auto uploads = net::placement_upload_commands("с пульта", net::write_placement(big));
        std::string last;
        for (const auto& line : uploads) last = s->command(line, quit);
        check(uploads.size() > 1 && last.find("41 trains") != std::string::npos, "placement upload in " + std::to_string(uploads.size()) + " parts: " + last);
        std::string upload_error;
        const auto uploaded = placement_file_read(s->route(), "с пульта", upload_error);
        check(uploaded && uploaded->trains.size() == 41 && uploaded->trains.back().number == 3039 && uploaded->trains.front().name == u"Электричка",
              "the upload's file as sent");

        // The autosave: every train as "autosave"; at the next start the
        // last run's kept as "autosave-previous".
        const auto autosaved = autosave_placement(s->game(), s->route());
        check(autosaved.find("1 trains") != std::string::npos, "autosave: " + autosaved);
        keep_previous_autosave(s->route());
        check(placement_text(s->route(), server::autosave_previous_name).has_value() && !placement_text(s->route(), server::autosave_name).has_value(),
              "the last run's autosave kept as autosave-previous");

        // The placement generator (testers 2026-11-29): trains by the rules,
        // one a track, each within the bounds, an electric engine only under
        // its line; saved and loaded then as any placement.
        (void)s->command("placement clear", quit);
        // The consists are read on a thread from the session's start.
        std::string generated = s->command("generate 8 mass 50-700 length 10-250 seed 11", quit);
        check(generated.starts_with("generated: ") || generated.starts_with("the consists are still being read"), "generate at once: " + generated);
        for (int wait = 0; wait < 1800 && generated.starts_with("the consists are still being read"); ++wait) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            generated = s->command("generate 8 mass 50-700 length 10-250 seed 11", quit);
        }
        const auto generated_count = s->game().standing_trains().size();
        std::size_t generated_listed = 0;
        bool bounded = true;
        std::istringstream report(generated);
        for (std::string line; std::getline(report, line);) {
            if (!line.starts_with("  train ")) continue;
            ++generated_listed;
            const auto stats = line.rfind('(', line.find(" t, "));
            double mass = 0.0, length = 0.0;
            bounded = bounded && stats != std::string::npos && std::sscanf(line.c_str() + stats, "(%lf t, %lf m", &mass, &length) == 2 &&
                      mass >= 49.5 && mass <= 700.5 && length >= 9.5 && length <= 250.5;
        }
        check(generated.rfind("generated: ", 0) == 0 && generated_count > 0 && generated_listed == generated_count, "generate: " + generated.substr(0, generated.find('\n')));
        check(bounded, "generate: each train within the mass and length asked");
        check(generated.find("electric, no line") == std::string::npos, "generate: no electric engine where no line hangs");
        check(s->command("generate 2 nonsense", quit).starts_with("usage"), "generate: a word it does not know");
        (void)s->command("placement save сгенерировано", quit);
        (void)s->command("placement clear", quit);
        const auto loaded = s->command("placement load сгенерировано", quit);
        check(s->game().standing_trains().size() == generated_count, "the generated placement saved and loaded: " + loaded);
        (void)s->command("placement clear", quit);
    }
    (void)s->command("quit", quit);
    check(quit, "quit stops a session's console");
    s.reset();
    std::error_code fs_error;
    std::filesystem::remove_all(data, fs_error);
}

} // namespace

// The placement's file (net/placement.hpp): the single player's older
// format read, includes resolved (a loop and a missing one), the route's
// check, an upload's lines back to the text.
void placement_format() {
    const std::string old =
        "# openRTS placement: trains to put down beside the others\nversion=1\nroute=Kuban_RTS\n\n[train]\nname=ЭД9М #2\nrole=standing\n"
        "front=1203 45.5 0\ncar=ED9M\ted9m-0032-1\t1\t0\t0\tcast_iron,cast_iron\ncar=ED9M\ted9m-0032-2\t0\t1\t1\t\n";
    std::string error;
    const auto read = net::parse_placement(old, error);
    check(error.empty() && read.route == "Kuban_RTS" && read.trains.size() == 1, "the single player's older placement read");
    if (read.trains.size() == 1) {
        const auto& t = read.trains.front();
        check(t.name == u"ЭД9М #2" && t.node == 1203 && std::abs(t.offset - 45.5) < 1e-9 && !t.forward && t.cars.size() == 2 && t.kind == 0,
              "its train: name, place, cars, STATIC");
        check(t.cars.size() == 2 && t.cars[0].file == u"ED9M\\ed9m-0032-1.eng" && t.cars[1].file == u"ED9M\\ed9m-0032-2.wag" &&
                  t.cars[1].flags == 1u && t.cars[0].shoes == "cast_iron,cast_iron",
              "its cars: files, flipped, shoes");
    }
    // Written and read back: the new fields too.
    net::Placement p{.route = "Kuban_RTS", .includes = {"депо"}};
    p.trains.push_back({.number = 7, .name = u"Маневровый", .notes = u"строка 1\r\nстрока 2", .kind = 3, .subtype = 2, .state = 1, .node = 10,
                        .offset = 2.5, .forward = true});
    p.trains.back().cars.push_back({.flags = 0x301u, .handbrake = 0.5f, .file = u"ChME3\\chme3.eng", .shoes = "composite,composite"});
    const auto again = net::parse_placement(net::write_placement(p), error);
    check(error.empty() && again.includes == p.includes && again.trains.size() == 1 && again.trains.front().notes == p.trains.front().notes &&
              again.trains.front().cars.front().chocks() == 3 && again.trains.front().cars.front().shoes == "composite,composite" &&
              again.trains.front().cars.front().handbrake && std::abs(*again.trains.front().cars.front().handbrake - 0.5f) < 1e-3,
          "written and read back: includes, notes, chocks, shoes, handbrake");
    // A includes B and C (missing); B includes A (a loop): A's train, B's once.
    std::map<std::string, std::string> files;
    net::Placement b;
    b.includes = {"A"};
    b.trains.push_back({.number = 2, .node = 11});
    files["B"] = net::write_placement(b);
    net::Placement a;
    a.includes = {"B", "C"};
    a.trains.push_back({.number = 1, .node = 12});
    std::vector<std::string> problems;
    const auto all = net::resolve_placement(a, "A", [&](const std::string& name) -> std::optional<std::string> {
        const auto it = files.find(name);
        return it == files.end() ? std::nullopt : std::optional<std::string>(it->second);
    }, problems);
    check(all.size() == 2 && all[0].number == 1 && all[0].from.empty() && all[1].number == 2 && all[1].from == "B", "includes: B's train once, from B");
    check(problems.size() == 1 && problems.front().find("C") == 0, "includes: the missing one told");
    check(net::placement_route_fits("kuban_rts", "Kuban_RTS") && !net::placement_route_fits("Kuban_RTS", "Other") && net::placement_route_fits("", "Other"),
          "the route's check");
    // An upload's lines: the text back from their payloads (the 6th word).
    const auto text = net::write_placement(p);
    std::string payload;
    for (const auto& line : net::placement_upload_commands("x y", text)) {
        const auto words = server::command_words(line);
        check(words.size() == 6 && words[2] == "x y", "an upload line's words");
        if (words.size() == 6) payload += words[5];
    }
    check(net::placement_from_line(payload) == text, "the upload's text back");
}

// Cars as entities, step 1 (docs/car-architecture.md): the server's world
// gives each car a CarId; a coupling, a cut in the middle and the coupling
// back keep every car's id and order; a train deleted retires its cars' ids
// (found no more, never given again).
void car_identity() {
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    game.tick(0.0);
    const auto& cars = game.car_registry();
    // Both on node 1 (100 m), 16 m cars: train 1 ahead (front at 90 m),
    // train 2 8 m behind its rear.
    check(game.add_train(new_train(car, 1, 90.0, 101), error) == 1u, "ids: train 1: " + error);
    check(game.add_train(new_train(car, 1, 50.0, 102), error) == 2u, "ids: train 2: " + error);
    const auto a = game.car_ids(1), b = game.car_ids(2);
    check(a.size() == 2 && b.size() == 2 && cars.size() == 4, "ids: each car has one");
    std::set<std::uint32_t> distinct;
    for (const auto& list : {a, b})
        for (const auto id : list) distinct.insert(id.value);
    check(distinct.size() == 4 && !distinct.contains(0), "ids: four, all valid, all different");
    // Where train 1 stood, a train that cannot be placed: no id taken.
    check(!game.add_train(new_train(car, 1, 85.0, 199), error), "ids: not placed over train 1");
    error.clear();
    check(cars.size() == 4 && cars.last() == 6u && !cars.alive(simulation::CarId{5}) && !cars.alive(simulation::CarId{6}),
          "ids: the unplaced train's two ids retired, not alive");

    check(game.couple(1, 2, error), "ids: coupled: " + error);
    const auto joined = game.car_ids(1);
    auto ahead = b;
    ahead.insert(ahead.end(), a.begin(), a.end()); // train 2 ahead of train 1's front
    auto behind = a;
    behind.insert(behind.end(), b.begin(), b.end());
    check(joined.size() == 4 && (joined == ahead || joined == behind), "ids: the coupled train holds both trains' cars in order");
    check(game.car_ids(2).empty() && cars.size() == 4, "ids: train 2 gone into train 1, its cars alive");

    // A cut in the middle (before car 2), then the server couples them back.
    check(game.cut(1, 2, error), "ids: cut in the middle: " + error);
    std::uint32_t part = 0;
    for (const auto& t : game.trains())
        if (t.id != 1) part = t.id;
    const auto head = game.car_ids(1), tail = game.car_ids(part);
    check(head == std::vector<simulation::CarId>(joined.begin(), joined.begin() + 2) &&
              tail == std::vector<simulation::CarId>(joined.begin() + 2, joined.end()),
          "ids: the cut: each part keeps its cars' ids, in order");
    check(game.couple(1, part, error), "ids: coupled back: " + error);
    check(game.car_ids(1) == joined, "ids: coupled back: the same ids in the same order");
    check(cars.size() == 4, "ids: still four cars");

    // Deleted: its ids are found no more, and new cars never get them.
    const auto before = cars.last();
    check(game.remove_train(1, error), "ids: train 1 deleted: " + error);
    bool any_alive = false;
    for (const auto id : joined) any_alive = any_alive || cars.alive(id);
    check(!any_alive && cars.size() == 0, "ids: a deleted train's cars are found no more");
    check(game.add_train(new_train(car, 1, 90.0, 103), error).has_value(), "ids: a new train: " + error);
    bool reused = false;
    for (const auto id : game.car_ids(game.trains().front().id))
        for (const auto old : joined) reused = reused || id == old || id.value <= before;
    check(!reused, "ids: a new train's cars never take an old id");
}

// The other way round (testers 2026-12-07, a double traction cut): the part
// cut off holds the owner's own cab, the cars left the cab of the player he
// took in; those go back to that player, the part stays the owner's. Until
// then both stayed Alice's and Bob helped in an engine nobody drove.
void handover_cut_owner_part() {
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    game.tick(0.0);
    const auto hello = net::encode_openrts_hello(net::openrts_features | net::openrts_feature_handover);
    game.connected(1, "127.0.0.1:1");
    game.received(1, P(Package::login), login(u"Alice"));
    take_reply(rec, 1);
    game.received(1, P(Package::openrts_hello), hello);
    game.connected(2, "127.0.0.1:2");
    game.received(2, P(Package::login), login(u"Bob"));
    take_reply(rec, 2);
    game.received(2, P(Package::openrts_hello), hello);
    check(game.add_train(new_train(car, 1, 45.0, 101), error) == 1u && game.add_train(new_train(car, 2, 60.0, 102), error) == 2u,
          "owner's part: two trains: " + error);
    check(game.assign(1, "Alice", error) && game.assign(2, "Bob", error), "owner's part: Alice's and Bob's: " + error);
    game.received(1, P(Package::snapshot), {});
    game.received(2, P(Package::snapshot), {});
    // Alice's front to Bob's rear: his cars 0 and 1, hers 2 and 3.
    game.received(1, P(Package::couple), net::encode_couple({.a = 1, .b = 2, .end_a = 1, .end_b = 0}));
    const auto seat = (102u << 18) | 0u;
    for (const auto& part : net::encode_handover(1, seat, net::Bytes(100, 7))) game.received(2, P(Package::openrts_handover), part);
    // She drives from her own first car (her motion says so).
    game.received(1, P(Package::openrts_train_motion), net::encode_openrts_motion({.train = 1, .rear_cab = 0, .cab_car = 2}));
    rec.out[1].clear();
    rec.out[2].clear();
    // The cut before car 2, the rear part (hers, with her cab) cut off.
    check(game.cut(1, 2, error), "owner's part: cut: " + error);
    const auto alice = take(rec, 1);
    bool asked = false;
    for (const auto& g : alice)
        if (g.id == P(Package::openrts_handover_ask))
            if (const auto ask = net::decode_handover_ask(g.body)) asked = ask->train == 1 && ask->into == 1 && ask->why == 2;
    check(asked, "owner's part: Alice hands train 1 (the cars left, Bob's cab) back to Bob");
    // His view of the train went at the cut: its place comes before it is
    // his, or he has nothing to drive.
    bool bobs = false, placed = false;
    for (const auto& g : take(rec, 2)) {
        if (g.id == P(Package::train_pos))
            if (const auto pos = net::decode_train_pos(g.body); pos && pos->train == 1 && !bobs) placed = true;
        if (g.id == P(Package::train_assign) && g.body.size() > 4 && g.body[4] == 1) bobs = true;
    }
    check(bobs, "owner's part: Bob is told train 1 is his");
    check(placed, "owner's part: Bob gets train 1's place before it");
    const auto trains = game.trains();
    check(trains.size() == 2, "owner's part: two trains");
    for (const auto& t : trains)
        check(t.owner == (t.id == 1 ? "Bob" : "Alice"), "owner's part: train " + std::to_string(t.id) + " is " + t.owner + "'s");
}

// Coupling two openRTS players' trains (the handover, 2026-11-30): Bob,
// taken in, hands his cars over and goes on as Alice's helper; the part
// with his cab cut off is his again, Alice handing it back.
void handover() {
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    game.tick(0.0);
    const auto hello = net::encode_openrts_hello(net::openrts_features | net::openrts_feature_handover);
    game.connected(1, "127.0.0.1:1");
    game.received(1, P(Package::login), login(u"Alice"));
    take_reply(rec, 1);
    game.received(1, P(Package::openrts_hello), hello);
    game.connected(2, "127.0.0.1:2");
    game.received(2, P(Package::login), login(u"Bob"));
    take_reply(rec, 2);
    game.received(2, P(Package::openrts_hello), hello);
    check(game.add_train(new_train(car, 1, 45.0, 101), error) == 1u && game.add_train(new_train(car, 2, 60.0, 102), error) == 2u,
          "the handover: two trains: " + error);
    check(game.assign(1, "Alice", error) && game.assign(2, "Bob", error), "Alice's and Bob's: " + error);
    game.received(1, P(Package::snapshot), {});
    game.received(2, P(Package::snapshot), {});
    rec.out[1].clear();
    rec.out[2].clear();
    const auto notes = [&](const std::vector<Got>& got) {
        std::vector<net::HelperNote> out;
        for (const auto& g : got)
            if (g.id == P(Package::helper))
                if (const auto n = net::decode_helper_note(g.body)) out.push_back(*n);
        return out;
    };

    // Alice's train 1 runs into Bob's 2: Bob is asked for his cars first.
    game.received(1, P(Package::couple), net::encode_couple({.a = 1, .b = 2, .end_a = 1, .end_b = 0}));
    auto got = take(rec, 2);
    check(ids(got) == std::vector<std::uint16_t>{P(Package::openrts_handover_ask), P(Package::train_assign), P(Package::couple),
                                                 P(Package::train_id), P(Package::train_pos)},
          "Bob: hand your cars over, then not yours, the coupling, the id, the place");
    if (const auto ask = got.empty() ? std::nullopt : net::decode_handover_ask(got[0].body))
        check(ask->train == 2 && ask->into == 1 && ask->why == 1, "his train 2 into Alice's 1, taken in");
    else
        check(false, "the ask reads");
    take(rec, 1);
    // He hands them over in two parts; he drove from his first car.
    const auto seat = (102u << 18) | 0u;
    const auto parts = net::encode_handover(1, seat, net::Bytes(20000, 7));
    check(parts.size() == 2, "20000 bytes: two parts");
    game.received(2, P(Package::openrts_handover), parts[0]);
    check(take(rec, 1).empty(), "Alice gets nothing till all the parts came");
    game.received(2, P(Package::openrts_handover), parts[1]);
    got = take(rec, 1);
    std::size_t handed = 0;
    for (const auto& g : got)
        if (g.id == P(Package::openrts_handover)) ++handed;
    const auto alice = notes(got);
    check(handed == 2, "Alice gets both parts: " + std::to_string(handed));
    check(alice.size() == 1 && alice[0].kind == net::HelperKind::helper && alice[0].value == 1 && alice[0].train == 1, "Alice: Bob is her helper");
    auto bob = notes(take(rec, 2));
    check(bob.size() == 1 && bob[0].kind == net::HelperKind::helping && bob[0].value == static_cast<std::uint8_t>(net::HelperState::helping) &&
              bob[0].train == 1,
          "Bob: helping on train 1");
    game.received(2, P(Package::openrts_handover), parts[1]);
    check(take(rec, 1).empty(), "a part once the handover is done goes nowhere");

    // Bob's cars are ahead of hers (her front to his rear): a cut before car
    // 2 with the front part (side 1) takes his cab off. Alice hands it back.
    game.received(1, P(Package::uncouple), net::encode_uncouple({.train = 1, .car = 2, .part = 100244, .side = 1}));
    got = take(rec, 1);
    check(ids(got) == std::vector<std::uint16_t>{P(Package::train_id), P(Package::openrts_handover_ask), P(Package::train_assign), P(Package::helper)},
          "Alice: the part's id, hand it over, not yours, Bob helps no more");
    std::uint32_t part = 0;
    if (const auto change = got.empty() ? std::nullopt : net::decode_train_id_change(got[0].body)) part = change->second;
    if (const auto ask = got.size() > 1 ? net::decode_handover_ask(got[1].body) : std::nullopt)
        check(ask->train == part && ask->into == part && ask->why == 2, "the part, given to its cab's player");
    got = take(rec, 2);
    check(ids(got) == std::vector<std::uint16_t>{P(Package::uncouple), P(Package::train_pos), P(Package::train_pos), P(Package::helper),
                                                 P(Package::train_assign)},
          "Bob: the cut, both parts' places, helping no more, the part is his");
    check(got.size() == 5 && got[4].body.size() > 4 && got[4].body[4] == 1, "Bob's 0x4601 says his");
    game.received(1, P(Package::openrts_handover), net::encode_handover(part, 0, net::Bytes(100, 3)).front());
    check(ids(take(rec, 2)) == std::vector<std::uint16_t>{P(Package::openrts_handover)}, "Bob gets the part's cars");
    {
        const auto trains = game.trains();
        check(trains.size() == 2, "two trains again");
        for (const auto& t : trains)
            check(t.owner == (t.id == part ? "Bob" : "Alice"), "train " + std::to_string(t.id) + " is " + t.owner + "'s");
    }

    // An older openRTS (no handover in its hello) loses its train as in RTS.
    game.connected(3, "127.0.0.1:3");
    game.received(3, P(Package::login), login(u"Carl"));
    take_reply(rec, 3);
    game.received(3, P(Package::openrts_hello), net::encode_openrts_hello());
    const auto c = game.add_train(new_train(car, 3, 60.0, 103), error).value_or(0u);
    check(c != 0 && game.assign(c, "Carl", error), "Carl's train: " + error);
    game.received(3, P(Package::snapshot), {});
    rec.out[3].clear();
    rec.out[1].clear();
    game.received(1, P(Package::couple), net::encode_couple({.a = 1, .b = c, .end_a = 0, .end_b = 1}));
    check(ids(take(rec, 3)).front() == P(Package::train_assign), "Carl: not asked, not his");

    // Alice, running at 3 m/s, comes up to Bob's part, standing: her client
    // tells the coupling first, yet his standing train takes hers in, and
    // she hears of the coupling too (testers 2026-12-02).
    {
        const auto send_pos = [&](const std::uint32_t uid, const std::uint32_t train, const float speed) {
            std::size_t cars = 0;
            for (const auto& t : game.trains())
                if (t.id == train) cars = t.cars;
            net::TrainPos pos;
            pos.node = 1;
            pos.offset = 18.0f;
            pos.speed = speed;
            for (std::size_t i = 0; i < cars; ++i) pos.cars.push_back({8.0 + 16.0 * static_cast<double>(cars - 1 - i), speed, 0.0f});
            game.received(uid, P(Package::train_pos), net::encode_train_pos(train, pos));
        };
        send_pos(1, 1, 3.0f);
        send_pos(2, part, 0.0f);
        rec.out[1].clear();
        rec.out[2].clear();
        game.received(1, P(Package::couple), net::encode_couple({.a = 1, .b = part, .end_a = 1, .end_b = 0}));
        const auto alice_got = ids(take(rec, 1));
        check(!alice_got.empty() && alice_got.front() == P(Package::openrts_handover_ask),
              "the standing one takes in: Alice, who came up, hands her cars over");
        check(std::find(alice_got.begin(), alice_got.end(), P(Package::couple)) != alice_got.end(), "Alice hears of the coupling");
        const auto trains = game.trains();
        check(trains.size() == 1 && trains[0].id == part && trains[0].owner == "Bob", "one train, Bob's part, his");
        take(rec, 2);
    }

}

// Who came up in a coupling of two openRTS players' trains (testers
// 2026-12-04): the one that closed on it faster is taken in, whichever
// client told the coupling first; a pusher catching a moving train up too,
// and at walking pace the motion's speed counts, the position's older.
void came_up() {
    auto network = switch_track();
    const auto car = car_definition();
    const auto hello = net::encode_openrts_hello(net::openrts_features | net::openrts_feature_handover);
    // Each train's speed along its car list as its position (every 1.5 s)
    // and, later, its motion (10 a second; NaN: none) say.
    struct Speeds {
        float pos{}, motion{};
    };
    // Who is asked for his cars (1 Alice, 2 Bob, 0 nobody) when `sender`'s
    // client tells the coupling; the ends: 1 the front, 0 the rear.
    const auto taken = [&](const server::ConnectionId sender, const Speeds alice, const Speeds bob, const std::uint8_t alice_end,
                           const std::uint8_t bob_end) {
        Recorder rec;
        server::ServerOptions options;
        options.route_id = "testroute";
        options.description = server::game_description("TestRoute", 1);
        server::GameServer game(rec, options, *network, nullptr);
        std::string error;
        game.tick(0.0);
        for (const server::ConnectionId c : {1u, 2u}) {
            game.connected(c, "127.0.0.1:" + std::to_string(c));
            game.received(c, P(Package::login), login(c == 1 ? u"Alice" : u"Bob"));
            take_reply(rec, c);
            game.received(c, P(Package::openrts_hello), hello);
        }
        if (game.add_train(new_train(car, 1, 45.0, 101), error) != 1u || game.add_train(new_train(car, 2, 60.0, 102), error) != 2u ||
            !game.assign(1, "Alice", error) || !game.assign(2, "Bob", error))
            return -1;
        game.received(1, P(Package::snapshot), {});
        game.received(2, P(Package::snapshot), {});
        game.tick(1.0);
        for (const server::ConnectionId c : {1u, 2u}) {
            const auto s = c == 1 ? alice : bob;
            net::TrainPos pos;
            pos.node = c;
            pos.offset = 18.0f;
            pos.speed = s.pos;
            for (std::size_t i = 0; i < 2; ++i) pos.cars.push_back({8.0 + 16.0 * static_cast<double>(1 - i), s.pos, 0.0f});
            game.received(c, P(Package::train_pos), net::encode_train_pos(c, pos));
        }
        game.tick(2.0);
        for (const server::ConnectionId c : {1u, 2u}) {
            const auto s = c == 1 ? alice : bob;
            if (std::isnan(s.motion)) continue;
            net::OpenrtsMotion m;
            m.train = c;
            m.node = c;
            m.offset = 18.0f;
            m.speed = s.motion;
            game.received(c, P(Package::openrts_train_motion), net::encode_openrts_motion(m));
        }
        rec.out[1].clear();
        rec.out[2].clear();
        const std::uint32_t other = sender == 1 ? 2u : 1u;
        game.received(sender, P(Package::couple),
                      net::encode_couple({.a = sender, .b = other, .end_a = sender == 1 ? alice_end : bob_end, .end_b = sender == 1 ? bob_end : alice_end}));
        int asked = 0;
        for (const server::ConnectionId c : {1u, 2u}) {
            const auto got = take(rec, c);
            if (!got.empty() && got.front().id == P(Package::openrts_handover_ask)) asked = static_cast<int>(c);
        }
        return asked;
    };
    const float none = std::numeric_limits<float>::quiet_NaN();
    // Bob pushes: his front to Alice's rear, both running ahead, he a little
    // faster (the 0.3 m/s rule took the first message's order).
    check(taken(2, {10.0f, 10.0f}, {10.1f, 10.1f}, 0, 1) == 2, "came up: the pusher, his client first, is taken in by the train ahead");
    check(taken(1, {10.0f, 10.0f}, {10.1f, 10.1f}, 0, 1) == 2, "came up: the pusher, the train ahead's client first, is taken in too");
    // At walking pace: Alice's older position says she stood, her motion
    // that she comes on at 0.15 m/s to Bob's standing engine.
    check(taken(1, {0.0f, 0.15f}, {0.0f, none}, 1, 0) == 1, "came up: at walking pace, by the motion's speed");
    check(taken(2, {0.0f, 0.15f}, {0.0f, none}, 1, 0) == 1, "came up: at walking pace, the standing one's client first");
    // Backing onto it: her rear closes as she runs rear first.
    check(taken(2, {-1.0f, -1.0f}, {0.0f, 0.0f}, 0, 1) == 1, "came up: backing onto a standing train");
    // Both standing (a coupling the console made): the sender's takes in.
    check(taken(1, {0.0f, none}, {0.0f, none}, 1, 0) == 2, "came up: both standing, the sender's train takes the other in");
}

// A train's owners (docs/train-owners.md, 2026-11-30): Bob, taken in,
// owns Alice's train with her, in his cab; away and back he is seated
// again; while she is away it stands for him; the dispatcher adds Carl
// and takes him off; Bob gives his share up.
void owners() {
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    double now = 0.0;
    game.tick(now);
    const auto hello = net::encode_openrts_hello(net::openrts_features | net::openrts_feature_handover | net::openrts_feature_owners);
    const auto come = [&](const server::ConnectionId c, const std::u16string& nick) {
        game.connected(c, "127.0.0.1:" + std::to_string(c));
        game.received(c, P(Package::login), login(nick));
        take_reply(rec, c);
        game.received(c, P(Package::openrts_hello), hello);
    };
    const auto notes = [&](const server::ConnectionId c) {
        std::vector<net::HelperNote> out;
        for (const auto& g : take(rec, c))
            if (g.id == P(Package::helper))
                if (const auto n = net::decode_helper_note(g.body)) out.push_back(*n);
        return out;
    };
    const auto is = [](const net::HelperNote& n, const net::HelperState state, const std::uint32_t train) {
        return n.kind == net::HelperKind::helping && n.value == static_cast<std::uint8_t>(state) && n.train == train;
    };
    const auto owners_of = [&](const std::uint32_t train) {
        for (const auto& t : game.trains())
            if (t.id == train) return t.owners;
        return std::vector<std::string>{};
    };
    come(1, u"Alice");
    come(2, u"Bob");
    check(game.add_train(new_train(car, 1, 45.0, 101), error) == 1u && game.add_train(new_train(car, 2, 60.0, 102), error) == 2u,
          "owners: two trains: " + error);
    check(game.assign(1, "Alice", error) && game.assign(2, "Bob", error), "owners: Alice's and Bob's: " + error);
    game.received(1, P(Package::snapshot), {});
    game.received(2, P(Package::snapshot), {});
    rec.out[1].clear();
    rec.out[2].clear();

    // Alice takes Bob's train in; his cars come: he owns hers with her, in his cab.
    game.received(1, P(Package::couple), net::encode_couple({.a = 1, .b = 2, .end_a = 1, .end_b = 0}));
    const auto seat = (102u << 18) | 0u;
    for (const auto& part : net::encode_handover(1, seat, net::Bytes(100, 7))) game.received(2, P(Package::openrts_handover), part);
    auto bob = notes(2);
    check(bob.size() == 1 && is(bob[0], net::HelperState::owner, 1) && bob[0].seat == seat && bob[0].nick == u"Alice",
          "owners: Bob owns train 1 with Alice, in his cab");
    auto alice = notes(1);
    check(alice.size() == 1 && alice[0].kind == net::HelperKind::helper && alice[0].value == 2 && alice[0].user != 0,
          "owners: Alice: Bob owns it with her");
    check(owners_of(1) == std::vector<std::string>{"Bob"}, "owners: train 1's owners: Bob");

    // Bob away: still an owner; back, at its controls again, in his cab.
    game.closed(2);
    check(owners_of(1) == std::vector<std::string>{"Bob"}, "owners: Bob away owns it still");
    take(rec, 1);
    come(3, u"Bob");
    game.tick(now += 0.1);
    bob = notes(3);
    check(bob.size() == 1 && is(bob[0], net::HelperState::owner, 1) && bob[0].seat == seat, "owners: Bob back: seated again (in the menu)");
    game.received(3, P(Package::snapshot), {});
    take(rec, 3);

    // Alice away: it stands; Bob told so, an owner still. She is back: seated.
    game.closed(1);
    bob = notes(3);
    check(bob.size() == 1 && is(bob[0], net::HelperState::owner_away, 1), "owners: Alice away: Bob told it stands");
    game.tick(now += 0.1);
    check(notes(3).empty(), "owners: told once");
    come(4, u"Alice");
    game.received(4, P(Package::snapshot), {});
    game.tick(now += 0.1);
    bob = notes(3);
    check(bob.size() == 1 && is(bob[0], net::HelperState::owner, 1), "owners: Alice back: Bob at its controls again");
    take(rec, 4);

    // His cab: the one he watches now (a cut takes him with it).
    game.received(3, P(Package::helper_input), net::encode_helper_input({.kind = net::HelperInputKind::watch, .train = 1, .car = 0}));
    take(rec, 4);

    // The dispatcher adds Carl, then takes him off.
    come(5, u"Carl");
    take(rec, 5);
    check(game.add_owner(1, "Carl", true, error), "owners: Carl added: " + error);
    auto carl = notes(5);
    check(carl.size() == 1 && is(carl[0], net::HelperState::owner, 1) && carl[0].seat == 0, "owners: Carl at its controls (its first cab)");
    check(owners_of(1) == std::vector<std::string>{"Bob", "Carl"}, "owners: Bob and Carl");
    check(game.add_owner(1, "Carl", false, error), "owners: Carl off: " + error);
    carl = notes(5);
    check(carl.size() == 1 && is(carl[0], net::HelperState::ended, 1), "owners: Carl at its controls no more");
    check(!game.add_owner(1, "Alice", true, error), "owners: Alice runs it: not added");

    // Bob out on foot and back through a door, the doors shut: an owner
    // still, in the car he came in by (testers 2026-12-02: a guest).
    game.received(3, P(Package::helper), net::encode_helper_note({.kind = net::HelperKind::ask, .train = 1, .seat = seat}));
    bob = notes(3);
    check(!bob.empty() && is(bob.back(), net::HelperState::owner, 1) && bob.back().seat == seat,
          "owners: Bob back aboard by a door: an owner, in his cab");
    check(owners_of(1) == std::vector<std::string>{"Bob"}, "owners: Bob owns it still after the door");
    take(rec, 4);

    // Bob gives his share up.
    game.received(3, P(Package::helper), net::encode_helper_note({.kind = net::HelperKind::ask, .train = 0}));
    bob = notes(3);
    check(bob.size() == 1 && is(bob[0], net::HelperState::ended, 1), "owners: Bob gave it up");
    check(owners_of(1).empty(), "owners: Alice's alone");
    game.tick(now += 0.1);
    check(notes(3).empty(), "owners: not seated again");

    // Guests (stage 2): Dave at shut doors is refused; at open passenger
    // doors he comes aboard, his hand stops at the server; Alice gives him
    // the controls and his hand reaches her.
    come(6, u"Dave");
    game.received(6, P(Package::snapshot), {});
    take(rec, 6);
    const auto in_at = (101u << 18) | 1u;
    game.received(6, P(Package::helper), net::encode_helper_note({.kind = net::HelperKind::ask, .train = 1, .seat = in_at}));
    auto dave = notes(6);
    check(dave.size() == 1 && is(dave[0], net::HelperState::refused, 1), "guests: shut doors, no right: refused");
    game.received(6, P(Package::helper), net::encode_helper_note({.kind = net::HelperKind::ask, .train = 1, .value = 1, .seat = in_at}));
    dave = notes(6);
    check(dave.size() == 1 && is(dave[0], net::HelperState::guest, 1) && dave[0].seat == in_at, "guests: in by the open doors, at his car");
    take(rec, 4);
    const auto hand = net::encode_helper_input({.kind = net::HelperInputKind::operate, .train = 1, .car = 0, .id = 3, .state = 1});
    game.received(6, P(Package::helper_input), hand);
    check(take(rec, 4).empty(), "guests: no controls: his hand stops at the server");
    game.received(4, P(Package::helper), net::encode_helper_note({.kind = net::HelperKind::rights, .value = 3, .nick = u"Dave"}));
    dave = notes(6);
    check(dave.size() == 1 && is(dave[0], net::HelperState::guest_controls, 1), "guests: Alice gave him the controls");
    take(rec, 4);
    game.received(6, P(Package::helper_input), hand);
    check(ids(take(rec, 4)) == std::vector<std::uint16_t>{P(Package::helper_input)}, "guests: his hand reaches Alice");
}

// The chat and the voice (net/voice.hpp, 2026-12-06): lines to everyone or
// to one, the history for those who come later; voice by distance, the
// dispatcher everywhere, at most five talks a listener, switched off.
void chat_voice() {
    auto network = switch_track();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    options.consoles = true;
    server::GameServer game(rec, options, *network, nullptr);
    double now = 0.0;
    game.tick(now);
    const auto hello = net::encode_openrts_hello(net::openrts_player_features);
    // A player at tile_x (2048 m each) of the route.
    const auto join = [&](const server::ConnectionId c, const std::u16string& nick, const std::int16_t tile_x, const float x = 10.0f) {
        game.connected(c, "127.0.0.1:" + std::to_string(c));
        game.received(c, P(Package::login), login(nick));
        take_reply(rec, c);
        game.received(c, P(Package::openrts_hello), hello);
        game.received(c, P(Package::snapshot), {});
        net::PlayerPosition p;
        p.tile_x = tile_x;
        p.x = x;
        p.z = 50.0f;
        game.received(c, P(Package::player_pos), net::encode_player_pos(p));
    };
    const auto chats = [&](const server::ConnectionId c) {
        std::vector<net::ChatMessage> out;
        for (const auto& g : take(rec, c))
            if (g.id == P(Package::openrts_chat))
                if (auto m = net::decode_chat(g.body)) out.push_back(*m);
        return out;
    };
    const auto voices = [&](const server::ConnectionId c) {
        std::vector<net::VoiceFrame> out;
        for (const auto& g : take(rec, c))
            if (g.id == P(Package::openrts_voice))
                if (auto f = net::decode_voice(g.body)) out.push_back(*f);
        return out;
    };
    join(1, u"Alice", 0);
    {
        std::optional<std::uint16_t> features;
        for (const auto& g : take(rec, 1))
            if (g.id == P(Package::openrts_hello)) features = net::decode_openrts_hello(g.body);
        check(features && (*features & net::openrts_feature_chat) && (*features & net::openrts_feature_voice),
              "chat: the hello's answer has the chat and the voice");
    }
    join(2, u"Bob", 2);    // 4096 m from Alice
    join(3, u"Carol", 8);  // 16 km from Alice
    game.connected(4, "127.0.0.1:4");
    game.received(4, P(Package::console_login), login(u"DSP"));
    take_reply(rec, 4);
    for (const server::ConnectionId c : {1, 2, 3, 4}) take(rec, c);

    // To everyone: all four, Alice's nick put on, the text trimmed.
    game.received(1, P(Package::openrts_chat), net::encode_chat({.from = u"Mallory", .text = u"  Привет всем  "}));
    bool all = true;
    for (const server::ConnectionId c : {1, 2, 3, 4}) {
        const auto got = chats(c);
        all = all && got.size() == 1 && got[0].from == u"Alice" && got[0].text == u"Привет всем" && got[0].kind == net::ChatKind::all;
    }
    check(all, "chat: a line to everyone, with its sender's nick");
    game.received(4, P(Package::openrts_chat), net::encode_chat({.text = u"2104, на 3 путь"}));
    const auto from_dsp = chats(1);
    check(from_dsp.size() == 1 && from_dsp[0].dispatcher && from_dsp[0].from == u"DSP", "chat: the dispatcher's line marked");
    for (const server::ConnectionId c : {2, 3, 4}) take(rec, c);
    // To one player: he and the sender alone; an unknown one: the server says so.
    game.received(1, P(Package::openrts_chat), net::encode_chat({.kind = net::ChatKind::personal, .to = u"Bob", .text = u"лично"}));
    const auto to_bob = chats(2);
    check(to_bob.size() == 1 && to_bob[0].kind == net::ChatKind::personal && to_bob[0].to == u"Bob" && chats(1).size() == 1 &&
              chats(3).empty() && chats(4).empty(),
          "chat: a personal line to him and its sender alone");
    game.received(1, P(Package::openrts_chat), net::encode_chat({.kind = net::ChatKind::personal, .to = u"Nobody", .text = u"?"}));
    const auto none = chats(1);
    check(none.size() == 1 && none[0].kind == net::ChatKind::server && chats(2).empty(), "chat: no such player, the server says");
    game.received(1, P(Package::openrts_chat), net::encode_chat({.kind = net::ChatKind::server, .text = u"fake"}));
    game.received(1, P(Package::openrts_chat), net::encode_chat({.text = u"   "}));
    check(chats(2).empty(), "chat: a player's \"server\" line and an empty one go nowhere");
    // At most 8 lines in 10 s: Alice has sent 4 (the empty one too, not
    // the "server" one).
    for (int i = 0; i < 6; ++i) game.received(1, P(Package::openrts_chat), net::encode_chat({.text = u"много"}));
    check(chats(2).size() == 4, "chat: lines beyond 8 in 10 s dropped");
    now = 11.0;
    game.tick(now);
    game.received(1, P(Package::openrts_chat), net::encode_chat({.text = u"снова"}));
    check(chats(2).size() == 1, "chat: the next 10 s take lines again");
    take(rec, 3);
    game.chat(u"Сервер перезапустится через 5 минут");
    const auto server_line = chats(3);
    check(server_line.size() == 1 && server_line[0].kind == net::ChatKind::server, "chat: the server's own line");
    for (const server::ConnectionId c : {1, 2, 4}) take(rec, c);
    // Who comes later gets the last lines.
    join(5, u"Dave", 0);
    const auto history = chats(5);
    check(history.size() == 8 && history.back().kind == net::ChatKind::server && history.front().text == u"Привет всем",
          "chat: the history for one who came later (lines to everyone and the server's)");
    game.received(5, P(Package::openrts_hello), hello);
    check(chats(5).empty(), "chat: the history once (his openRTS says hello again in the game)");

    // The voice: Bob 4 km off hears Alice at 1 - 0.8 * 0.41, Carol 16 km
    // off not, the dispatcher at 70%, Alice not herself.
    for (const server::ConnectionId c : {1, 2, 3, 4, 5}) take(rec, c);
    game.received(1, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{1, 2, 3}}));
    const auto bob = voices(2);
    check(bob.size() == 1 && bob[0].speaker == 1 && bob[0].nick == u"Alice" && std::abs(bob[0].gain - 0.672f) < 0.01f &&
              std::abs(bob[0].signal - 0.59f) < 0.01f && bob[0].opus == net::Bytes({1, 2, 3}) && bob[0].distance == 4096,
          "voice: Bob 4 km off hears Alice at about 67%, told 4096 m");
    check(voices(3).empty() && voices(1).empty(), "voice: not beyond 10 km, nor to the speaker");
    const auto dsp = voices(4);
    check(dsp.size() == 1 && std::abs(dsp[0].gain - 0.7f) < 0.01f && dsp[0].distance == net::voice_no_distance,
          "voice: the dispatcher hears at 70%, no distance");
    check(voices(5).size() == 1, "voice: Dave at Alice's place hears her");
    game.received(4, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{9}}));
    const auto carol = voices(3);
    check(carol.size() == 1 && carol[0].dispatcher && std::abs(carol[0].gain - 0.7f) < 0.01f, "voice: the dispatcher heard 16 km off at 70%");
    for (const server::ConnectionId c : {1, 2, 5}) take(rec, c);
    game.received(1, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .last = true}));
    game.received(4, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .last = true}));
    for (const server::ConnectionId c : {1, 2, 3, 4, 5}) take(rec, c);

    // Near: Dave at Alice's place hears her radio talk directly, from her
    // place; Eve 30 m off by radio. Aloud: Dave and Eve directly, Bob 4 km
    // off and the dispatcher not at all.
    join(6, u"Eve", 0, 40.0f);
    for (const server::ConnectionId c : {1, 2, 3, 4, 5, 6}) take(rec, c);
    game.received(1, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{1}}));
    const auto dave_radio = voices(5);
    const auto eve_radio = voices(6);
    check(dave_radio.size() == 1 && dave_radio[0].place && dave_radio[0].place->x == 10.0f && dave_radio[0].distance == 0 &&
              dave_radio[0].gain == 1.0f && !dave_radio[0].aloud,
          "voice: a radio talk within 15 m heard directly, from the speaker's place");
    check(eve_radio.size() == 1 && !eve_radio[0].place && eve_radio[0].distance == 30, "voice: 30 m off by radio");
    game.received(1, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .last = true}));
    for (const server::ConnectionId c : {1, 2, 3, 4, 5, 6}) take(rec, c);
    game.received(1, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .aloud = true, .opus = net::Bytes{1}}));
    const auto dave_aloud = voices(5);
    const auto eve_aloud = voices(6);
    check(dave_aloud.size() == 1 && dave_aloud[0].place && dave_aloud[0].aloud && eve_aloud.size() == 1 && eve_aloud[0].place &&
              voices(2).empty() && voices(4).empty() && voices(3).empty(),
          "voice: aloud heard directly within 50 m, not by radio, not by the dispatcher");
    game.received(4, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .aloud = true, .opus = net::Bytes{1}}));
    const auto dsp_aloud = voices(2);
    check(dsp_aloud.size() == 1 && !dsp_aloud[0].aloud && !dsp_aloud[0].place, "voice: a dispatcher's \"aloud\" goes by radio");
    game.received(4, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .last = true}));
    game.received(1, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .last = true, .aloud = true}));
    for (const server::ConnectionId c : {1, 2, 3, 4, 5, 6}) take(rec, c);

    // Five talks at once a listener: six dispatchers talk, Carol hears five;
    // one ends, the sixth comes through.
    for (server::ConnectionId c = 10; c < 16; ++c) {
        game.connected(c, "127.0.0.1:" + std::to_string(c));
        game.received(c, P(Package::console_login), login(u"D" + std::u16string(1, static_cast<char16_t>(u'0' + (c - 10)))));
        take_reply(rec, c);
    }
    now = 12.0;
    game.tick(now);
    std::set<std::uint32_t> heard;
    for (server::ConnectionId c = 10; c < 16; ++c) {
        game.received(c, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{1}}));
        for (const auto& f : voices(3)) heard.insert(f.speaker);
    }
    check(heard.size() == net::voice_channels, "voice: at most five talks at once to a listener");
    game.received(10, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .last = true}));
    take(rec, 3);
    game.received(15, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .opus = net::Bytes{1}}));
    check(voices(3).size() == 1, "voice: a talk ended makes room for another");
    // Talks silent for half a second free their places too: Carol's five
    // are quiet, D0 talks again.
    now = 13.0;
    game.tick(now);
    game.received(10, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{1}}));
    check(voices(3).size() == 1, "voice: talks gone quiet free their places");

    // Off: the players told, nothing relayed; the chat stays.
    for (const server::ConnectionId c : {1, 2}) take(rec, c);
    game.set_voice(false);
    std::optional<std::uint16_t> off;
    for (const auto& g : take(rec, 1))
        if (g.id == P(Package::openrts_hello)) off = net::decode_openrts_hello(g.body);
    check(off && (*off & net::openrts_feature_chat) && !(*off & net::openrts_feature_voice), "voice off: told in the hello's answer");
    game.received(1, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{1}}));
    check(voices(2).empty(), "voice off: nothing relayed");
    game.received(1, P(Package::openrts_chat), net::encode_chat({.text = u"а чат есть"}));
    check(chats(2).size() == 1, "voice off: the chat stays");
}

// The voice recorded (VoiceRecorder, 2026-12-06): the players told, each
// talk an Ogg Opus file with right pages, a lost frame kept as lost, the
// table of the talks; a talk whose end was lost ended by the tick.
void voice_records() {
    auto network = switch_track();
    const auto folder = std::filesystem::temp_directory_path() /
                        ("openrts-voice-records-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    {
        Recorder rec;
        server::ServerOptions options;
        options.route_id = "testroute";
        options.description = server::game_description("TestRoute", 1);
        options.consoles = true;
        options.voice_records = folder;
        server::GameServer game(rec, options, *network, nullptr);
        double now = 0.0;
        game.tick(now);
        const auto hello = net::encode_openrts_hello(net::openrts_player_features);
        for (const server::ConnectionId c : {1, 2}) {
            game.connected(c, "127.0.0.1:" + std::to_string(c));
            game.received(c, P(Package::login), login(c == 1 ? u"Alice" : u"Bob"));
            take_reply(rec, c);
            game.received(c, P(Package::openrts_hello), hello);
            game.received(c, P(Package::snapshot), {});
            game.received(c, P(Package::player_pos), player_pos());
        }
        std::optional<std::uint16_t> features;
        bool told = false;
        for (const auto& g : take(rec, 1)) {
            if (g.id == P(Package::openrts_hello)) features = net::decode_openrts_hello(g.body);
            if (g.id == P(Package::openrts_chat))
                if (const auto m = net::decode_chat(g.body); m && m->kind == net::ChatKind::server && m->text.find(u"records") != std::u16string::npos)
                    told = true;
        }
        check(features && (*features & net::openrts_feature_voice_recorded) != 0 && told,
              "voice records: the players told (the hello's answer, a server line in the chat)");
        game.connected(3, "127.0.0.1:3");
        game.received(3, P(Package::console_login), login(u"DSP"));
        take_reply(rec, 3);
        bool console_told = false;
        for (const auto& g : take(rec, 3))
            if (g.id == P(Package::openrts_chat)) console_told = true;
        check(console_told, "voice records: the dispatcher told in the chat");
        check(!std::filesystem::exists(folder), "voice records: no folder before a talk");
        // Alice: frames 0, 1, 3 (2 lost on the way), the end.
        game.received(1, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{0x7B, 1, 2, 3}}));
        game.received(1, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .opus = net::Bytes{0x7B, 4, 5}}));
        game.received(1, P(Package::openrts_voice), net::encode_voice({.sequence = 3, .opus = net::Bytes{0x7B, 6}}));
        game.received(1, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .opus = net::Bytes{0x7B, 9}})); // late
        game.received(1, P(Package::openrts_voice), net::encode_voice({.sequence = 4, .last = true}));
        // Bob: one frame, its end lost; ended a second later.
        game.received(2, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{0x7B, 7}}));
        now = 0.5;
        game.tick(now);
        now = 2.0;
        game.tick(now);
    }
    // The table: its head and a line a talk.
    std::vector<std::vector<std::string>> rows;
    {
        std::ifstream in(folder / "talks.csv", std::ios::binary);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::vector<std::string> cells;
            std::size_t from = 0;
            for (;;) {
                const auto semicolon = line.find(';', from);
                cells.push_back(line.substr(from, semicolon == std::string::npos ? std::string::npos : semicolon - from));
                if (semicolon == std::string::npos) break;
                from = semicolon + 1;
            }
            rows.push_back(std::move(cells));
        }
    }
    check(rows.size() == 3 && rows[0].size() == 11 && rows[0][0] == "\xEF\xBB\xBF" "date", "voice records: talks.csv, its head and two talks");
    if (rows.size() == 3 && rows[1].size() == 11 && rows[2].size() == 11) {
        const auto& alice = rows[1][5] == "Alice" ? rows[1] : rows[2];
        const auto& bob = rows[1][5] == "Alice" ? rows[2] : rows[1];
        check(alice[5] == "Alice" && alice[6] == "no" && alice[7] == "by radio" && alice[8] == "2" && alice[9] == "1" && alice[1].size() == 12 && alice[4] == "12:00:00",
              "voice records: Alice's line (not a dispatcher, heard by Bob and the dispatcher, one frame lost, the time to the ms, the game's)");
        check(bob[5] == "Bob" && bob[9] == "0", "voice records: Bob's talk, its end lost, ended");
        // Alice's file: OpusHead, OpusTags, the frames; each page's CRC right.
        const auto file = folder / alice[10];
        std::ifstream in(file, std::ios::binary);
        const net::Bytes bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::size_t at = 0;
        int pages = 0;
        bool crcs = true, head = false, tags = false, ended = false;
        std::uint64_t granule = 0;
        std::vector<net::Bytes> packets;
        while (at + 27 <= bytes.size() && std::equal(bytes.begin() + static_cast<std::ptrdiff_t>(at), bytes.begin() + static_cast<std::ptrdiff_t>(at) + 4, "OggS")) {
            const auto segments = bytes[at + 26];
            std::size_t body = 0;
            for (std::size_t i = 0; i < segments; ++i) body += bytes[at + 27 + i];
            const auto size = 27 + segments + body;
            if (at + size > bytes.size()) break;
            net::Bytes page(bytes.begin() + static_cast<std::ptrdiff_t>(at), bytes.begin() + static_cast<std::ptrdiff_t>(at + size));
            std::uint32_t stored = 0;
            for (int i = 0; i < 4; ++i) stored |= static_cast<std::uint32_t>(page[22 + i]) << (8 * i);
            std::fill(page.begin() + 22, page.begin() + 26, std::uint8_t{0});
            crcs = crcs && server::ogg_crc(page) == stored;
            granule = 0;
            for (int i = 0; i < 8; ++i) granule |= static_cast<std::uint64_t>(page[6 + i]) << (8 * i);
            std::size_t p = 27 + segments;
            net::Bytes packet;
            for (std::size_t i = 0; i < segments; ++i) {
                packet.insert(packet.end(), page.begin() + static_cast<std::ptrdiff_t>(p), page.begin() + static_cast<std::ptrdiff_t>(p + page[27 + i]));
                p += page[27 + i];
                if (page[27 + i] < 255) packets.push_back(std::exchange(packet, {}));
            }
            ended = (page[5] & 4) != 0;
            ++pages;
            at += size;
        }
        if (packets.size() >= 2) {
            head = packets[0].size() == 19 && std::string(packets[0].begin(), packets[0].begin() + 8) == "OpusHead";
            const std::string t(packets[1].begin(), packets[1].end());
            tags = t.starts_with("OpusTags") && t.find("ARTIST=Alice") != std::string::npos && t.find("OPENRTS_GAME_TIME=12:00:00") != std::string::npos;
        }
        check(at == bytes.size() && pages == 3 && crcs && head && tags && ended,
              "voice records: Alice's file is Ogg Opus (its head, its tags, the frames, the CRCs, the end)");
        check(packets.size() == 6 && packets[4] == net::Bytes{0x78} && packets[5] == net::Bytes({0x7B, 6}) && granule == 4 * 960,
              "voice records: the frame lost written as a lost one (its TOC alone), the late one dropped");
    }
    std::error_code removed;
    std::filesystem::remove_all(folder, removed);
}

int main(int argc, char** argv) {
    // The checks read the server's messages in English (they are Russian by
    // default, 2026-12-03).
    ui::set_ui_language(ui::UiLanguage::english);
    if (argc > 1) {
        content(argv[1]);
        session(argv[1]);
        if (failures == 0) std::cout << "server content: all checks passed\n";
        return failures == 0 ? 0 : 1;
    }
    route_database();
    placement_format();
    game();
    helpers();
    handover();
    handover_cut_owner_part();
    came_up();
    owners();
    fast_positions();
    car_identity();
    station_segments();
    segment_waits();
    hand_route();
    map_routes();
    over_tcp();
    over_udp();
    chat_voice();
    voice_records();
    if (failures == 0) std::cout << "server: all checks passed\n";
    return failures == 0 ? 0 : 1;
}
