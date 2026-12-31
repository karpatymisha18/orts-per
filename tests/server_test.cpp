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
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>

#include <openrts/mods/host.hpp>
#include <sstream>
#include <string>
#include <mutex>
#include <thread>
#include <vector>

#include <zlib.h>

#include <openrts/formats/cargo.hpp>
#include <openrts/formats/route_database.hpp>
#include <openrts/formats/route_world.hpp>
#include <openrts/formats/signal_config.hpp>
#include <openrts/formats/signal_script.hpp>
#include <openrts/formats/track_database.hpp>
#include <openrts/formats/track_sections.hpp>
#include <openrts/net/bots.hpp>
#include <openrts/net/datagram.hpp>
#include <openrts/net/connection.hpp>
#include <openrts/net/packages.hpp>
#include <openrts/net/placement.hpp>
#include <openrts/net/play.hpp>
#include <openrts/net/snapshot.hpp>
#include <openrts/net/voice.hpp>
#include <openrts/net/world.hpp>
#include <openrts/server/console.hpp>
#include <openrts/server/forms.hpp>
#include <openrts/server/game_server.hpp>
#include <openrts/server/packet_dump.hpp>
#include <openrts/server/proxy_protocol.hpp>
#include <openrts/server/voice_recorder.hpp>
#include <openrts/server/server_route.hpp>
#include <openrts/server/session.hpp>
#include <openrts/server/station_routes.hpp>
#include <openrts/ui/text.hpp>
#include <openrts/server/transport.hpp>
#include <openrts/simulation/joint_items.hpp>
#include <openrts/simulation/electronic_map.hpp>
#include <openrts/simulation/retarders.hpp>
#include <openrts/simulation/signals.hpp>
#include <openrts/simulation/track_traveller.hpp>
#include <openrts/simulation/track_network.hpp>
#include <openrts/simulation/train.hpp>
#include "test_temp.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
// Windows' old macros, names in the tests below.
#undef near
#undef far
#undef small
#undef interface
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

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
    std::map<server::ConnectionId, std::vector<net::v2::Message>> messages; // protocol v2's own
    void send(const server::ConnectionId to, net::Bytes bytes) override {
        auto& b = out[to];
        b.insert(b.end(), bytes.begin(), bytes.end());
    }
    void send_message(const server::ConnectionId to, const std::uint32_t type, net::Bytes body) override {
        messages[to].push_back({type, std::move(body)});
    }
    void close(const server::ConnectionId to) override { closed.insert(to); }
    // Let go at once (2026-12-20): its last word recorded, closed.
    std::set<server::ConnectionId> dropped;
    void drop(const server::ConnectionId to, net::Bytes last, const std::uint32_t type) override {
        if (type != 0) messages[to].push_back({type, std::move(last)});
        else if (!last.empty()) send(to, std::move(last));
        dropped.insert(to);
        closed.insert(to);
    }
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
std::optional<Reply> take_reply(Recorder& rec, const server::ConnectionId c, const bool keep_console_handshake = false) {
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
    // Most tests only need the common login reply. Consume exactly the
    // three DSP handshake frames, not the chat history and radio-zone
    // packages which follow them (the dispatcher needs those too).
    if (!keep_console_handshake) {
        const auto frames = net::split_frames(bytes);
        if (frames.frames.size() >= 3 && frames.frames[0].id == P(Package::console_login_reply) &&
            frames.frames[1].id == P(Package::console_wait_admin) && frames.frames[2].id == P(Package::console_loading)) {
            const auto& last = frames.frames[2];
            const auto consumed = last.offset + 6 + last.body.size();
            bytes.erase(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(consumed));
        }
    }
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

    // Refusals: a wrong version, a console while consoles are disabled, not a login.
    game.connected(9, "127.0.0.1:9");
    game.received(9, P(Package::login), login(u"Old", 100));
    check(rec.out[9].size() == 2 && rec.out[9][0] == 0x05 && rec.out[9][1] == 0x47 && rec.closed.contains(9), "protocol 100: 0x4705 and closed");
    game.connected(10, "10.0.0.5:10");
    game.received(10, P(Package::console_login), login(u"DSP"));
    const auto dsp_login_reply = take_reply(rec, 10, true);
    const auto dsp_login_events = take(rec, 10);
    const bool dsp_login_data_ok =
        dsp_login_reply && dsp_login_reply->version == 101 && dsp_login_reply->description == options.description &&
        dsp_login_reply->season == options.season && dsp_login_reply->weather == options.weather && dsp_login_reply->route == u"testroute" &&
        dsp_login_reply->counts[0] == 20 && dsp_login_reply->counts[1] == 0 && dsp_login_reply->counts[2] == 1 &&
        dsp_login_reply->counts[3] == 2;
    const bool no_duplicate_dsp_events =
        std::none_of(dsp_login_events.begin(), dsp_login_events.end(), [](const Got& g) {
            return g.id == P(Package::console_login_reply) || g.id == P(Package::console_wait_admin) ||
                   g.id == P(Package::console_loading);
        });
    check(dsp_login_reply.has_value() && !rec.closed.contains(10),
          "a console from elsewhere connects and waits for manual admission");
    check(dsp_login_data_ok, "RTS DSP metadata comes from the raw 0x4600 login reply");
    check(no_duplicate_dsp_events, "RTS DSP receives no duplicate 0x4501/0x4502 network packages");
    const auto waiting_users = game.users();
    const auto waiting_dsp = std::find_if(waiting_users.begin(), waiting_users.end(),
        [](const server::UserSummary& user) { return user.nick == "DSP"; });
    check(waiting_dsp != waiting_users.end() && waiting_dsp->console && waiting_dsp->rts_dsp_waiting,
          "RTS DSP is listed as waiting for manual admission");
    const auto before_manual_admission = take(rec, 10);
    check(std::none_of(before_manual_admission.begin(), before_manual_admission.end(),
                       [](const Got& packet) { return packet.id == P(Package::console_loading); }),
          "RTS DSP does not receive 0x4503 before dispatcher approval");
    check(waiting_dsp != waiting_users.end() && game.admit_rts_dsp(waiting_dsp->id, error), "the dispatcher can manually admit the waiting RTS DSP");
    const auto dsp_admission = take(rec, 10);
    check(dsp_admission.size() == 1 && dsp_admission.front().id == P(Package::console_loading) &&
          dsp_admission.front().body.empty(), "manual admission sends exactly one empty 0x4503 package");
    const auto admitted_users = game.users();
    const auto admitted_dsp = std::find_if(admitted_users.begin(), admitted_users.end(),
        [](const server::UserSummary& user) { return user.nick == "DSP"; });
    check(admitted_dsp != admitted_users.end() && !admitted_dsp->rts_dsp_waiting,
          "manual admission clears the waiting status");
    // Complete the legacy DSP handshake: after 0x4503 the console asks
    // for 0x4608 and, unlike a player without a train, must receive the
    // startup world so its dispatcher view can finish loading.
    game.received(10, P(Package::snapshot), {});
    const auto dsp_world_bytes = rec.out[10];
    rec.out[10].clear();
    const auto dsp_world = net::read_snapshot(dsp_world_bytes);
    check(dsp_world.ok() && dsp_world.snapshot.root && dsp_world.snapshot.complete,
          "an admitted RTS DSP can request and receive the complete startup world without owning a train");
    const auto playing_dsp = game.users();
    const auto loaded_dsp = std::find_if(playing_dsp.begin(), playing_dsp.end(),
        [](const server::UserSummary& user) { return user.nick == "DSP"; });
    check(loaded_dsp != playing_dsp.end() && loaded_dsp->playing && !loaded_dsp->rts_dsp_waiting,
          "RTS DSP leaves admission wait after its startup snapshot is sent");
    {
        // The legacy RTS DSP console login is independent of the configured
        // dispatcher password; each connected DSP still waits for explicit approval.
        Recorder guarded_out;
        auto guarded_options = options;
        guarded_options.dispatcher_password = "пароль-7";
        server::GameServer guarded(guarded_out, guarded_options, *network, nullptr);
        const auto check_waiting = [&](const server::ConnectionId id, const char* description) {
            const auto users = guarded.users();
            const auto found = std::find_if(users.begin(), users.end(),
                [&](const server::UserSummary& user) { return user.connection == id; });
            check(found != users.end() && found->console && found->rts_dsp_waiting && found->connected, description);
            std::string admission_error;
            check(guarded.admit_rts_dsp(found != users.end() ? found->id : 0, admission_error), "a waiting RTS DSP can be manually admitted");
            const auto packets = take(guarded_out, id);
            check(std::count_if(packets.begin(), packets.end(),
                                [](const Got& packet) { return packet.id == P(Package::console_loading); }) == 1,
                  "manual approval sends one 0x4503 package");
        };
        guarded.connected(1, "10.0.0.5:1");
        guarded.received(1, P(Package::console_login), login(u"DSP"));
        check(take_reply(guarded_out, 1).has_value() && !guarded_out.closed.contains(1), "a console from elsewhere without a password connects");
        check_waiting(1, "a console without a password waits for approval");
        const auto check_not_waiting = [&](const server::ConnectionId id, const char* description) {
            const auto users = guarded.users();
            const auto found = std::find_if(users.begin(), users.end(),
                [&](const server::UserSummary& user) { return user.connection == id; });
            check(found != users.end() && found->console && !found->rts_dsp_waiting && found->connected, description);
            std::string admission_error;
            check(!guarded.admit_rts_dsp(id, admission_error), "an ordinary dispatcher console cannot use RTS DSP admission");
            const auto packets = take(guarded_out, id);
            check(std::none_of(packets.begin(), packets.end(),
                               [](const Got& packet) { return packet.id == P(Package::console_loading); }),
                  "an ordinary dispatcher console receives no RTS DSP 0x4503");
        };
        guarded.connected(2, "10.0.0.5:2");
        guarded.received(2, P(Package::console_login), console_login(u"DSP", u"пароль-8"));
        check(take_reply(guarded_out, 2).has_value() && !guarded_out.closed.contains(2), "a console with an obsolete/wrong password field connects");
        check_not_waiting(2, "a password-bearing console is not classified as legacy RTS DSP");
        guarded.connected(3, "10.0.0.5:3");
        guarded.received(3, P(Package::console_login), console_login(u"DSP", u"пароль-7"));
        check(take_reply(guarded_out, 3).has_value() && !guarded_out.closed.contains(3), "a console with a password field connects");
        check_not_waiting(3, "an authenticated dispatcher console is not classified as legacy RTS DSP");
        guarded.connected(4, "127.0.0.1:4");
        guarded.received(4, P(Package::console_login), login(u"DSP2"));
        check(take_reply(guarded_out, 4).has_value() && !guarded_out.closed.contains(4), "a console from this computer connects without a password");
        check_waiting(4, "a local legacy RTS DSP waits for approval too");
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
    {
        const auto blizzard = server::parse_precipitation("blizzard"), own = server::parse_precipitation("2,5");
        check(blizzard && blizzard->first == 5 && own && own->first == 4 && own->second == 2.5f && server::parse_precipitation("weather")->first == 0 &&
                  !server::parse_precipitation("9") && !server::parse_precipitation("hail"),
              "the rain's and snow's strength: words, RTS's density times a number (0.1 .. 3)");
        check(server::parse_bearing("nw") == 315.0f && server::parse_bearing("СЗ") == 315.0f && server::parse_bearing("-90") == 270.0f &&
                  server::parse_bearing("e") == 90.0f && !server::parse_bearing("up"),
              "where the wind blows from: points, Russian ones, degrees");
    }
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
        // Its category (testers 2026-12-21): a freight number makes it
        // freight, in that same 0x4605; set by hand it stays over a new
        // number; "auto" by its number again.
        const auto summary_of = [&](const std::uint32_t id) {
            for (const auto& s : game.trains())
                if (s.id == id) return s;
            return server::TrainSummary{};
        };
        check(net::decode_train_info(got[0].body)->subtype == 2 && summary_of(2).subtype == 2 && !summary_of(2).category_by_hand,
              "№2501: a freight train by its number");
        check(server::category_by_number(2001) == 2 && server::category_by_number(2998) == 2 && server::category_by_number(301) == 1 &&
                  server::category_by_number(698) == 1 && server::category_by_number(6001) == 1 && server::category_by_number(6998) == 1 &&
                  !server::category_by_number(2999) && !server::category_by_number(300) && !server::category_by_number(7000),
              "the number ranges: 2001-2998 freight, 301-698 and 6001-6998 passenger, else by the cars");
        check(game.set_category(2, std::uint16_t{1}, error), "train 2 passenger by hand: " + error);
        got = take(rec, 1);
        check(got.size() == 1 && got[0].id == P(Package::train_info) && net::decode_train_info(got[0].body)->subtype == 1,
              "Alice gets 0x4605 with the passenger category");
        check(ids(take(rec, 2)) == std::vector<std::uint16_t>{P(Package::train_assign), P(Package::train_info)}, "Bob, its driver: 0x4601 and 0x4605");
        check(game.set_number(2, 2502, error) && summary_of(2).subtype == 1 && summary_of(2).category_by_hand, "set by hand: a new number keeps it");
        check(!game.set_category(2, std::uint16_t{3}, error), "no category 3");
        check(game.set_category(2, std::nullopt, error) && summary_of(2).subtype == 2 && !summary_of(2).category_by_hand,
              "auto: by its number again, freight");
        check(game.set_number(2, 2501, error), "№2501 again: " + error);
        take(rec, 1);
        take(rec, 2);
        // Its state reset (testers 2026-12-21): not while a player has it.
        check(!game.reset_state(2, 0, error) && error.find("take it back") != std::string::npos, "a player's train is not reset: " + error);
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
        // How hard the rain and snow fall and the wind (openrts_weather_effects,
        // 0x45D8): to the consoles and openRTS players, not to RTS's; sent
        // only when changed, its numbers kept to their ranges.
        take(rec, 5);
        take(rec, 1);
        game.set_weather_effects({.strength = 5, .wind = 1, .wind_speed = 12.0f, .wind_from = 315.0f});
        std::optional<net::OpenrtsWeatherEffects> got_effects;
        for (const auto& g : take(rec, 5))
            if (g.id == P(Package::openrts_weather_effects)) got_effects = net::decode_openrts_weather_effects(g.body);
        check(got_effects && got_effects->strength == 5 && got_effects->wind == 1 && got_effects->wind_speed == 12.0f && got_effects->wind_from == 315.0f,
              "the console gets the blizzard and the north-west wind");
        bool effects_to_rts = false;
        for (const auto& g : take(rec, 1)) effects_to_rts = effects_to_rts || g.id == P(Package::openrts_weather_effects);
        check(!effects_to_rts, "an RTS player does not get the weather's effects");
        game.set_weather_effects(game.weather_effects());
        check(take(rec, 5).empty(), "the same weather's effects again: nothing sent");
        game.set_weather_effects({.strength = 9, .amount = 7.0f, .wind = 1, .wind_speed = 80.0f, .wind_from = 400.0f});
        check(game.weather_effects().strength == 0 && game.weather_effects().amount == 3.0f && game.weather_effects().wind_speed == 40.0f &&
                  std::abs(game.weather_effects().wind_from - 40.0f) < 1e-3f,
              "the weather's effects kept to their ranges");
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
    const auto player_places = std::count_if(got.begin(), got.end(), [](const Got& package) { return package.id == P(Package::player_pos); });
    const auto player_place = std::find_if(got.begin(), got.end(), [](const Got& package) { return package.id == P(Package::player_pos); });
    std::string player_place_detail = "packages=" + std::to_string(got.size()) + ", player_pos=" + std::to_string(player_places);
    if (player_place != got.end()) {
        player_place_detail += ", body=" + std::to_string(player_place->body.size());
        if (!player_place->body.empty()) player_place_detail += ", id=" + std::to_string(player_place->body[0]);
        if (player_place->body.size() > 44) player_place_detail += ", nick0=" + std::to_string(player_place->body[44]);
    }
    std::uint32_t alice_user_id = 0;
    for (const auto& user : game.users())
        if (user.nick == "Alice") alice_user_id = user.id;
    net::WireReader player_place_reader(player_place == got.end() ? net::ByteView{} : net::ByteView(player_place->body));
    const auto relayed_user_id = player_place_reader.u32();
    check(alice_user_id != 0 && player_places == 1 && player_place != got.end() && player_place->body.size() == 128 &&
              relayed_user_id == alice_user_id && player_place->body[44] == 'A',
          "Bob gets exactly one Alice player_pos record (" + player_place_detail + ", Alice user id=" + std::to_string(alice_user_id) + ")");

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
        // A new number, not train 2's freed by the coupling (protocol v2:
        // never twice in a session, v0.72.0).
        check(change->first == 100244 && change->second == 3, "local 100244 -> 3");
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

    // Alice leaves and comes back: her trains again, then the world. Her
    // train 1 running when her connection is lost (request 2026-12-23-8):
    // standing for Bob, back to her with its speed (owner_back_reach).
    {
        net::TrainPos pos;
        pos.node = 1;
        pos.offset = 18.0f;
        pos.direction = 0;
        pos.speed = 7.5f;
        pos.cars = {{24.0, 7.5f, 0.0f}, {8.0, 7.5f, 0.0f}};
        game.received(1, P(Package::train_pos), net::encode_train_pos(1, pos));
        take(rec, 2);
        const auto trains = game.trains();
        check(!trains.empty() && trains[0].id == 1 && std::abs(trains[0].speed - 7.5f) < 1e-3f,
              "Alice's train 1 runs at 7.5 m/s, got " + (trains.empty() ? std::string("none") : std::to_string(trains[0].id) + " at " + std::to_string(trains[0].speed)));
    }
    game.closed(1);
    {
        bool stands = false;
        for (const auto& g : take(rec, 2)) stands = stands || g.id == P(Package::train_stands);
        const auto trains = game.trains();
        check(stands && !trains.empty() && trains[0].stands && trains[0].speed == 0.0f, "Alice gone: her train stands for Bob");
    }
    game.connected(3, "127.0.0.1:3");
    game.received(3, P(Package::login), login(u"Alice"));
    check(take_reply(rec, 3).has_value(), "Alice again");
    got = take(rec, 3);
    check(got.size() == 2 && got[0].id == P(Package::train_assign) && got[1].id == P(Package::train_assign), "her two trains assigned again");
    game.received(3, P(Package::snapshot), {});
    {
        const auto read = net::read_snapshot(rec.out[3]);
        check(read.snapshot.trains.size() == 2, "and the world");
        float back = 0.0f;
        for (const auto& train : read.snapshot.trains)
            if (train.id == 1 && train.pos) back = train.pos->speed;
        check(std::abs(back - 7.5f) < 1e-3f, "her train 1 in her world with its speed when she left, got " + std::to_string(back));
    }
    rec.out[3].clear();
    {
        const auto trains = game.trains();
        check(!trains.empty() && trains[0].stands && trains[0].speed == 0.0f, "for the others her train 1 stands till its positions come");
    }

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
            answer.block = 2;
            const auto b = net::decode_console_route_answer(net::encode_console_route_answer(answer));
            check(b && b->block == 2, "console_route's answer: the track occupied (its plate) both ways");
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
    options.consoles = true; // a console hears of a train's head changing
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
        // The head by his active cab and its facing, not by the car he is
        // in (2026-12-20): turned round in his last car (a cab at each end of
        // one car, or the inner cab of a two-section engine), his cab faces
        // the first car's end: the head is there; his way set to back goes
        // with the cab change, the dispatcher's head stays over it.
        auto turned = from_rear;
        check(game.set_way(1, true, error) && game.head_of(1)->backing_set, "set to back before the cab change");
        turned.rear_cab = 0;
        game.received(1, P(Package::openrts_train_motion), net::encode_openrts_motion(turned));
        take(rec, 2);
        h = game.head_of(1);
        check(h && h->head_at_rear == false && !h->rear_first && h->cab_car == 1 && !h->backing_set,
              "turned round in his last car: the head where his cab faces, the first car's end; the way set goes");
        // No active cab told (he left it, or it is not loaded): the last one stays.
        auto none = turned;
        none.rear_cab = 0xFF;
        none.cab_car = 0xFFFF;
        game.received(1, P(Package::openrts_train_motion), net::encode_openrts_motion(none));
        take(rec, 2);
        h = game.head_of(1);
        check(h && h->head_at_rear == false && !h->rear_first && h->cab_car == 1, "no active cab told: the last head and its car stay");
        // The dispatcher's head goes with a cab change too, and the consoles
        // get one line for it (not again for the same cab).
        game.connected(7, "127.0.0.1:7");
        game.received(7, P(Package::console_login), login(u"DSP"));
        check(take_reply(rec, 7).has_value() && !rec.closed.contains(7), "a console for the head's line");
        rec.out[7].clear();
        (void)game.take_log();
        check(game.set_head(1, false, error) && game.head_of(1)->head_by_dispatcher, "the dispatcher sets the head at the first car");
        const auto head_line = ui::trf("train %s: its head changed, the driver went to another cab", "\x01");
        const auto head_tail = head_line.substr(head_line.find('\x01') + 1);
        const auto lines_to_console = [&] {
            int n = 0;
            for (const auto& g : take(rec, 7)) {
                if (g.id != P(Package::console_reply)) continue;
                net::WireReader r(g.body);
                if (net::to_utf8(r.text_u32()).find(head_tail) != std::string::npos) ++n;
            }
            return n;
        };
        game.received(1, P(Package::openrts_train_motion), net::encode_openrts_motion(from_rear));
        take(rec, 2);
        h = game.head_of(1);
        check(h && h->head_at_rear == true && !h->head_by_dispatcher && h->rear_first, "he sat down in the rear cab: the dispatcher's head goes, the head is the cab's");
        game.received(1, P(Package::openrts_train_motion), net::encode_openrts_motion(from_rear));
        take(rec, 2);
        check(lines_to_console() == 1, "the consoles: one line for the cab change, not again");
        int journal = 0;
        for (const auto& line : game.take_log()) journal += line.find(head_tail) != std::string::npos ? 1 : 0;
        check(journal == 1, "the journal: one line for it");
        game.closed(7);
        take(rec, 7);
        std::string unknown;
        check(!game.set_head(99, true, unknown) && !unknown.empty(), "no such train: refused");
        const std::vector<net::ConsoleHead> heads{{.train = 1, .head = 2, .head_by_dispatcher = true, .cab_car = 9, .way_set = 2, .motion = 1},
                                                  {.train = 4, .head = 0}};
        const auto heads_back = net::decode_console_heads(net::encode_console_heads(heads));
        check(heads_back && heads_back->size() == 2 && (*heads_back)[0].head == 2 && (*heads_back)[0].head_by_dispatcher &&
                  (*heads_back)[0].cab_car == 9 && (*heads_back)[0].way_set == 2 && (*heads_back)[0].motion == 1 && (*heads_back)[1].train == 4 &&
                  (*heads_back)[1].cab_car == 0xFFFF,
              "openrts_console_heads both ways");
        const auto bell = net::decode_console_approach(
            net::encode_console_approach({.train = 5, .number = 2001, .section = 2, .signal = u"ЧД", .station = u"Албаши", .item = 851}));
        check(bell && bell->train == 5 && bell->number == 2001 && bell->section == 2 && bell->item == 851 && bell->signal == u"ЧД" &&
                  bell->station == u"Албаши",
              "openrts_console_approach both ways");
        check(!net::decode_console_approach(net::encode_console_approach({.train = 5, .section = 3})), "an approach section but 1 or 2: refused");
        const std::vector<net::ConsoleWaitingRoute> waiting{
            {.train = 3, .why = u"junction 380 is on train 7's route", .waited = 42, .spans = {{.node = 12, .forward = false, .from = 30.5, .to = 2.0}}}};
        const auto waiting_back = net::decode_console_waiting(net::encode_console_waiting(waiting));
        check(waiting_back && waiting_back->size() == 1 && (*waiting_back)[0].train == 3 && (*waiting_back)[0].why == waiting[0].why &&
                  (*waiting_back)[0].waited == 42 && (*waiting_back)[0].spans.size() == 1 && !(*waiting_back)[0].spans[0].forward &&
                  (*waiting_back)[0].spans[0].from == 30.5,
              "openrts_console_waiting both ways");
        check(net::decode_console_waiting(net::encode_console_waiting({})).value().empty(), "no route waits: an empty list (clears them)");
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
        check(game.set_kind(1, 2, error) && kind_of() == 2, "train 1 made TRAFFIC where it stands (the server drives it): " + error);
        check(game.set_kind(1, 0, error) && kind_of() == 0, "train 1 STATIC again");
        // Its kept state reset (testers 2026-12-21): nobody's, so it can be;
        // the state chosen for its next driver, nothing kept.
        const auto standing = [&]() -> std::optional<server::StandingTrain> {
            for (auto& s : game.standing_trains())
                if (s.id == 1) return s;
            return std::nullopt;
        };
        check(game.reset_state(1, 2, error) && standing() && standing()->state == 2 && standing()->own_state.empty(),
              "train 1's state reset to running: " + error);
        check(game.reset_state(1, 0, error) && standing()->state == 0, "and to cold");
        check(!game.reset_state(1, 3, error), "no state 3");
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

// Track retarders (docs/track.md): set by the server, a console's 0x464B
// taken (a player's not), each change to everyone, the settings in the
// snapshot of one who joins later.
void retarders() {
    auto network = simulation::straight_test_track(2000.0);
    formats::RouteRetarders route;
    formats::RouteRetarder r;
    r.id = 4;
    r.name = "hump";
    r.position = formats::RoutePosition{.z = 300.0};
    r.max_force = 40000.0f;
    r.points.push_back({.radius = 10.0f, .decline = 5000.0f});
    r.points.push_back({.z = 20.0f, .radius = 10.0f, .decline = 5000.0f});
    r.initial = {0.0f, 0.0f};
    route.retarders.push_back(r);
    network->set_retarders(simulation::Retarders::build(route, *network));
    const auto setting = [&](const std::uint32_t point) { return network->retarders()->point(4, point)->setting; };
    const auto told = [&](const std::vector<Got>& got, const std::uint32_t point, const float value) {
        for (const auto& g : got)
            if (g.id == P(Package::track_object_value))
                if (const auto v = net::decode_track_object_value(g.body); v && v->object == 4 && v->index == point && v->value == value) return true;
        return false;
    };
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.consoles = true;
    server::GameServer game(rec, options, *network, nullptr);
    game.tick(0.0);
    game.connected(1, "127.0.0.1:1");
    game.received(1, P(Package::login), login(u"Alice"));
    take_reply(rec, 1);
    game.received(1, P(Package::openrts_hello), net::encode_openrts_hello());
    game.connected(2, "127.0.0.1:2");
    game.received(2, P(Package::console_login), login(u"DSP"));
    take_reply(rec, 2);
    game.received(1, P(Package::snapshot), {});
    game.received(2, P(Package::snapshot), {});
    rec.out[1].clear();
    rec.out[2].clear();

    std::string error;
    check(game.set_retarder(4, 0, 75.0f, error) && setting(0) == 75.0f && setting(1) == 0.0f, "the server sets a point");
    check(told(take(rec, 1), 0, 75.0f) && told(take(rec, 2), 0, 75.0f), "0x464B to the player and the console");
    check(game.set_retarder(4, -1, 140.0f, error) && setting(0) == 100.0f && setting(1) == 100.0f, "every point, held to 100 %");
    take(rec, 1);
    take(rec, 2);
    check(!game.set_retarder(5, 0, 10.0f, error) && !game.set_retarder(4, 2, 10.0f, error), "no such retarder or point");
    // The console's hand (RTS's 0x464B), a player's refused.
    game.received(2, P(Package::track_object_value), net::encode_track_object_value({.object = 4, .index = 1, .value = 30.0f}));
    check(setting(1) == 30.0f && told(take(rec, 1), 1, 30.0f), "the console's 0x464B set and sent on");
    take(rec, 2);
    game.received(1, P(Package::track_object_value), net::encode_track_object_value({.object = 4, .index = 1, .value = 90.0f}));
    check(setting(1) == 30.0f && take(rec, 1).empty() && take(rec, 2).empty(), "a player's refused");
    // One who joins later: the snapshot has them.
    game.connected(3, "127.0.0.1:3");
    game.received(3, P(Package::login), login(u"Bob"));
    take_reply(rec, 3);
    game.received(3, P(Package::openrts_hello), net::encode_openrts_hello());
    rec.out[3].clear();
    game.received(3, P(Package::snapshot), {});
    const auto read = net::read_snapshot(rec.out[3]);
    rec.out[3].clear();
    std::size_t found = 0;
    for (const auto& raw : read.snapshot.other)
        if (raw.id == P(Package::track_object_value))
            if (const auto v = net::decode_track_object_value(raw.body); v && v->object == 4)
                found += (v->index == 0 && v->value == 100.0f) || (v->index == 1 && v->value == 30.0f) ? 1 : 0;
    check(read.ok() && found == 2, "the snapshot has both points as set");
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
// A diamond crossing on the server's own routes (simulation/diamonds.hpp): the switch track's
// node 2 made 300 m long and crossed at its 200 m, at grade, by node 4 at 0.2 rad (its 100 m),
// node 4 running on to junction 21. Over the crossing only one route at a time, and none while
// a train stands on it.
std::unique_ptr<simulation::TrackNetwork> diamond_track() {
    const double h = 0.2;
    const auto run = [](const int count, const double x, const double z, const double heading) {
        std::string text;
        for (int i = 0; i < count; ++i)
            text += "1 0 0 0 0 1 1 00 0 0 " + std::to_string(x + 100.0 * i * std::sin(heading)) + " 0 " +
                    std::to_string(z + 100.0 * i * std::cos(heading)) + " 0 " + std::to_string(heading) + " 0 ";
        return text;
    };
    const auto vector = [&](const int index, const int count, const double x, const double z, const double heading, const std::string& pins) {
        return "TrackNode ( " + std::to_string(index) + " TrVectorNode ( TrVectorSections ( " + std::to_string(count) + " " +
               run(count, x, z, heading) + ") ) TrPins ( 1 1 " + pins + ") )\n";
    };
    const auto end = [](const int index, const std::string& pins) {
        return "TrackNode ( " + std::to_string(index) + " TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 " + pins + ") )\n";
    };
    const double x4 = -100.0 * std::sin(h), z4 = 300.0 - 100.0 * std::cos(h);
    const double xj = x4 + 200.0 * std::sin(h), zj = z4 + 200.0 * std::cos(h);
    const std::string nodes =
        vector(1, 1, 0.0, 0.0, 0.0, pin(10, 1) + pin(20, 1)) +
        "TrackNode ( 20 TrJunctionNode ( 0 7 0 ) UiD ( 0 0 55 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 2 " + pin(1, 0) + pin(2, 1) + pin(3, 1) + ") )\n" +
        vector(2, 3, 0.0, 100.0, 0.0, pin(20, 0) + pin(11, 1)) + vector(3, 1, 1.5, 100.0, 0.0, pin(20, 0) + pin(12, 1)) +
        vector(4, 2, x4, z4, h, pin(13, 1) + pin(21, 1)) +
        "TrackNode ( 21 TrJunctionNode ( 0 7 0 ) UiD ( 0 0 56 0 0 0 " + std::to_string(xj) + " 0 " + std::to_string(zj) + " 0 0 0 ) TrPins ( 1 2 " +
        pin(4, 0) + pin(5, 1) + pin(6, 1) + ") )\n" + vector(5, 1, xj, zj, h, pin(21, 0) + pin(14, 1)) +
        vector(6, 1, xj, zj, h + 0.15, pin(21, 0) + pin(15, 1)) + end(10, pin(1, 1)) + end(11, pin(2, 0)) + end(12, pin(3, 0)) + end(13, pin(4, 1)) +
        end(14, pin(5, 0)) + end(15, pin(6, 0));
    const std::string tdb = "SIMISA@@@@@@@@@@JINX0T0t______\nTrackDB ( Serial ( 1 ) TrackNodes ( 21\n" + nodes + ") TrItemTable ( 0\n) )\n";
    auto sections = formats::parse_track_sections(sections_text);
    auto db = formats::parse_track_database(tdb);
    check(sections.ok() && db.ok(), "the track with a diamond parses");
    return std::make_unique<simulation::TrackNetwork>(std::move(db), std::move(sections));
}

void diamond_routes() {
    auto network = diamond_track();
    const auto& diamonds = network->diamonds();
    check(diamonds.size() == 1 && diamonds[0].side[0].node == 2 && diamonds[0].side[1].node == 4 && std::abs(diamonds[0].side[0].at - 200.0) < 0.5,
          "the crossing of nodes 2 and 4 is a diamond");
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    server::GameServer game(rec, options, *network, nullptr);
    std::string error, result;
    double now = 0.0;
    game.tick(now);
    check(game.add_train(new_train(car, 2, 100.0, 101), error) == 1u, "train A on node 2: " + error);
    check(game.add_train(new_train(car, 4, 40.0, 102), error) == 2u, "train B on node 4: " + error);
    game.tick(now += 0.05);
    // Routes asked at the console's map (set_requested_route; RTS's plain hand route by length checks no other route).
    const auto to = [](const std::uint32_t node, const double offset) {
        server::GameServer::RouteRequest r;
        r.end = simulation::TrackLocation{node, offset, true};
        return r;
    };
    check(game.set_requested_route(1, to(2, 280.0), result), "A's route over the diamond: " + result);
    const auto shown = game.preview_route(2, to(4, 180.0));
    check(shown.ok && shown.warning.find("diamond crossing") != std::string::npos && shown.block == 1,
          "B's way over the other track shown with why it cannot be set, a hostile route's plate: " + shown.warning);
    check(!game.set_requested_route(2, to(4, 180.0), result) && result.find("diamond crossing") != std::string::npos && game.route_junctions(2).empty(),
          "B's route over the other track refused: " + result);
    ui::set_ui_language(ui::UiLanguage::russian);
    check(!game.set_requested_route(2, to(4, 180.0), result) && result.find("глухом пересечении") != std::string::npos, "and said in Russian: " + result);
    ui::set_ui_language(ui::UiLanguage::english);
    check(game.set_requested_route(2, to(4, 60.0), result), "B's short of the diamond is set: " + result);
    check(game.cancel_route(2, error), "and cancelled: " + error);
    check(game.cancel_route(1, error), "A's route cancelled: " + error);
    // Given up with A before it, its way is held a while yet (approach locking): the diamond too.
    game.tick(now += 1.0);
    check(!game.set_requested_route(2, to(4, 180.0), result) && result.find("diamond crossing") != std::string::npos,
          "B's still refused while A's way is held after it was given up: " + result);
    for (int i = 0; i < 400; ++i) game.tick(now += 0.5); // the 180 s it is held
    check(game.set_requested_route(2, to(4, 180.0), result), "now B's over the diamond is set: " + result);
    check(!game.set_requested_route(1, to(2, 280.0), result) && result.find("diamond crossing") != std::string::npos, "and A's refused: " + result);
    check(game.cancel_route(2, error), "B's route cancelled: " + error);
    // Train C standing on the crossing (its head at 210 m of node 2, 32 m long).
    check(game.add_train(new_train(car, 2, 210.0, 103), error) == 3u, "train C on the diamond: " + error);
    game.tick(now += 0.05);
    const auto under = game.preview_route(2, to(4, 180.0));
    check(under.warning.find("stands on a diamond crossing") != std::string::npos && under.block == 2, "B's way shown with C on it, a train's plate: " + under.warning);
    check(!game.set_requested_route(2, to(4, 180.0), result) && result.find("stands on a diamond crossing") != std::string::npos,
          "B's route refused while C stands on the other track: " + result);
    check(game.remove_train(3, error), "C taken away: " + error);
    game.tick(now += 0.05);
    check(game.set_requested_route(2, to(4, 180.0), result), "B's route is set: " + result);
}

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
    check(occupied.block == 2, "the console's plate: the track occupied");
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
    check(shunt.warning.find("the track is occupied") != std::string::npos && shunt.block == 2,
          "and said: the track occupied, the plate (" + shunt.warning + ")");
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
    check(oncoming.block == 1, "the console's plate: a hostile route");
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

// A station's throat with signals (testers 2026-12-10, Ильичевск-1): node 1
// (2000 m) with the home signal at 100 m and a signal before it at 1300 m
// (1200 m apart: more than a braking way), the junction at its end, node 2
// and node 3 (500 m each) with their exit signals at 400 m.
std::unique_ptr<simulation::TrackNetwork> throat_track() {
    const auto sections = [](const double x, const double z0, const int count) {
        std::string s = "TrVectorSections ( " + std::to_string(count) + " ";
        for (int i = 0; i < count; ++i) s += section(x, z0 + i * 100.0);
        return s + ") ";
    };
    const auto vector = [&](const int index, const double x, const double z0, const int count, const std::vector<int>& items,
                            const std::string& pins) {
        std::string refs = "TrItemRefs ( " + std::to_string(items.size()) + " ";
        for (const auto item : items) refs += "TrItemRef ( " + std::to_string(item) + " ) ";
        return "TrackNode ( " + std::to_string(index) + " TrVectorNode ( " + sections(x, z0, count) + refs + ") ) TrPins ( 1 1 " + pins +
               ") )\n";
    };
    const std::string nodes =
        vector(1, 0, 0, 20, {0, 3}, pin(10, 1) + pin(20, 1)) +
        "TrackNode ( 20 TrJunctionNode ( 0 7 0 ) UiD ( 0 0 55 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 2 " + pin(1, 0) + pin(2, 1) + pin(3, 1) +
        ") )\n" + vector(2, 0, 2000, 5, {1}, pin(20, 0) + pin(11, 1)) + vector(3, 1.5, 2000, 5, {2}, pin(20, 0) + pin(12, 1)) +
        "TrackNode ( 10 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 " + pin(1, 1) + ") )\n" +
        "TrackNode ( 11 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 " + pin(2, 0) + ") )\n" +
        "TrackNode ( 12 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 " + pin(3, 0) + ") )\n";
    const std::string items = "SignalItem ( TrItemId ( 0 ) TrItemSData ( 100 00000002 ) TrSignalType ( 00000000 0 0 TestHead ) )\n"
                              "SignalItem ( TrItemId ( 1 ) TrItemSData ( 400 00000002 ) TrSignalType ( 00000000 0 0 TestHead ) )\n"
                              "SignalItem ( TrItemId ( 2 ) TrItemSData ( 400 00000002 ) TrSignalType ( 00000000 0 0 TestHead ) )\n"
                              "SignalItem ( TrItemId ( 3 ) TrItemSData ( 1300 00000002 ) TrSignalType ( 00000000 0 0 TestHead ) )\n";
    const std::string tdb =
        "SIMISA@@@@@@@@@@JINX0T0t______\nTrackDB ( Serial ( 1 ) TrackNodes ( 20\n" + nodes + ") TrItemTable ( 4\n" + items + ") )\n";
    auto library = formats::parse_track_sections(sections_text);
    auto db = formats::parse_track_database(tdb);
    check(library.ok() && db.ok(), "the throat's track parses");
    return std::make_unique<simulation::TrackNetwork>(std::move(db), std::move(library));
}

// A train past the home signal on its route: the junctions between it and
// the next signal are held till it passes them, however far and slow it is
// (ЭЦ; before: only those it could not stop short of). Its route laid anew
// through the other track is refused; cancelled, they stay held.
void section_hold() {
    auto network = throat_track();
    const auto car = car_definition();
    auto config = std::make_shared<formats::SignalConfig>(formats::parse_signal_config(R"(SIMISA@@@@@@@@@@JINX0G0t______
LightsTab ( 1 LightsTabEntry ( "Red Light" colour ( 255 255 0 0 ) ) )
SignalTypes ( 1
	SignalType ( "TestHead"
		SignalFnType ( NORMAL )
		SignalLights ( 1 SignalLight ( 0 "Red Light" Position ( 0 3 0 ) Radius ( 0.1 ) ) )
		SignalDrawStates ( 2
			SignalDrawState ( 0 "Red" DrawLights ( 1 DrawLight ( 0 ) ) )
			SignalDrawState ( 1 "Green" )
		)
		SignalAspects ( 2
			SignalAspect ( STOP "Red" )
			SignalAspect ( CLEAR_2 "Green" )
		)
	)
)
SignalShapes ( 1
	SignalShape ( "test.s" "Test" SignalSubObjs ( 1 SignalSubObj ( 0 "HEAD" "Head" SigSubType ( SIGNAL_HEAD ) SigSubSType ( "TestHead" ) ) ) )
)
ScriptFiles ( ScriptFile ( sigscr.dat ) )
))"));
    auto scripts = std::make_shared<formats::SignalScriptFile>(formats::compile_signal_scripts(R"(  header line padding for the 32-character start of the search
SCRIPT TestHead
	extern float state;
	extern float draw_state;
	extern float def_draw_state ();
	state = SIGASP_STOP;
	draw_state = def_draw_state (state);
)", config.get()));
    std::vector<formats::WorldObjectPlacement> placements;
    for (std::uint32_t i = 0; i < 4; ++i) {
        formats::WorldObjectPlacement placement{.kind = formats::WorldObjectKind::signal, .uid = i, .shape_file = "test.s"};
        placement.signal_units.push_back({.sub_object = 0, .track_item = i});
        placements.push_back(placement);
    }
    simulation::SignalSystem signals(*network, config, scripts, placements);
    check(config->ok() && signals.heads().size() == 4 && signals.stats().unplaced == 0, "the throat's four signals placed");
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    server::GameServer game(rec, options, *network, &signals);
    std::string error, result;
    game.tick(0.0);
    // A standing on node 1, its head at 1360 m: past the signal at 1300 m,
    // 640 m short of the junction (far beyond what it could not stop short
    // of).
    check(game.add_train(new_train(car, 1, 1360.0, 101), error) == 1u, "train A past the signal: " + error);
    game.tick(0.05);
    server::GameServer::RouteRequest ahead;
    ahead.end = simulation::TrackLocation{2, 400.0, true};
    check(game.set_requested_route(1, ahead, result) && network->junction(20)->selected == 0, "A's route onto node 2: " + result);
    server::GameServer::RouteRequest aside;
    aside.end = simulation::TrackLocation{3, 400.0, true};
    const auto shown = game.preview_route(1, aside);
    check(shown.ok && shown.warning.find("junction 20") != std::string::npos, "the way onto node 3 shown with why not: " + shown.warning);
    check(!game.set_requested_route(1, aside, result) && result.find("junction 20") != std::string::npos &&
              network->junction(20)->selected == 0 && !game.route_junctions(1).empty(),
          "its route laid anew onto node 3 refused, the junction not thrown, the route kept: " + result);
    check(!game.set_junction(20, 1, std::nullopt, error) && network->junction(20)->selected == 0, "nor can the dispatcher throw it: " + error);
    check(game.cancel_route(1, error), "A's route cancelled: " + error);
    const auto held = game.releasing_routes();
    check(held.size() == 1 && held[0].junctions == std::vector<std::uint32_t>{20} && !held[0].quick && held[0].left > 170.0,
          "cancelled, A standing in its route: the junction held 3 minutes");
    check(!game.set_junction(20, 1, std::nullopt, error) && network->junction(20)->selected == 0, "still not thrown: " + error);
    // A train at the home signal (100 m), the signal at 1300 m a braking
    // way beyond: the junction past that is not in a route it is at, held
    // only the few seconds of a cancel (ЭЦ, testers 2026-12-10).
    game.remove_train(1, error);
    game.tick(0.1);
    check(game.releasing_routes().empty(), "A gone: nothing held");
    check(game.add_train(new_train(car, 1, 60.0, 102), error).has_value(), "train B short of the home signal: " + error);
    game.tick(0.15);
    const auto b = game.trains().back().id;
    check(game.set_requested_route(b, ahead, result), "B's route onto node 2: " + result);
    // Its route laid anew onto node 3 without a cancel: refused all the
    // same (ЭЦ: a set route's junctions are thrown by nothing till it is
    // cancelled; testers 2026-12-10).
    check(!game.set_requested_route(b, aside, result) && result.find("cancel it first") != std::string::npos &&
              network->junction(20)->selected == 0,
          "B's route laid anew onto node 3 without a cancel: refused: " + result);
    check(game.cancel_route(b, error), "B's route cancelled: " + error);
    auto quick = game.releasing_routes();
    check(quick.size() == 1 && quick[0].quick && quick[0].left > 3.0 && quick[0].left < 5.0 &&
              server::route_cancelled_text(game, b).find("free in 4 s") != std::string::npos,
          "the junction beyond the signal it is not at: held 4 s (" + server::route_cancelled_text(game, b) + ")");
    check(!game.set_requested_route(b, aside, result) && network->junction(20)->selected == 0, "not thrown at once: " + result);
    double clock = 0.15;
    for (int i = 0; i < 10; ++i) game.tick(clock += 0.5);
    check(game.releasing_routes().empty(), "5 s on: free");
    check(game.set_requested_route(b, aside, result) && network->junction(20)->selected == 1, "then onto node 3: " + result);
    check(game.cancel_route(b, error), "cancelled again: " + error);
    for (int i = 0; i < 10; ++i) game.tick(clock += 0.5);
    // Routes without a train. From the signal at 1300 m, B not at it (B is
    // before the home signal, a block section further back): free at once.
    server::GameServer::RouteRequest from_far;
    from_far.from = simulation::TrackLocation{1, 1300.0, true};
    from_far.end = ahead.end;
    const auto far_number = game.set_free_route(from_far, result);
    check(far_number.has_value(), "a route without a train from the signal at 1300 m: " + result);
    if (far_number) {
        check(game.cancel_free_route(*far_number, result) && game.releasing_routes().empty(), "cancelled, no train at it: free (" + result + ")");
    }
    // From the home signal, B at it: the junction is past the signal at
    // 1300 m, in the next route, which B is not at: the 4 s of a cancel.
    server::GameServer::RouteRequest from_home;
    from_home.from = simulation::TrackLocation{1, 100.0, true};
    from_home.end = ahead.end;
    const auto home_number = game.set_free_route(from_home, result);
    check(home_number.has_value(), "one from the home signal: " + result);
    if (home_number) {
        check(game.cancel_free_route(*home_number, result) && result.find("free in 4 s") != std::string::npos, "cancelled: " + result);
        const auto at_home = game.releasing_routes();
        check(at_home.size() == 1 && at_home[0].train == b && at_home[0].quick, "B at the home signal: the junction beyond the next one held 4 s");
    }
    for (int i = 0; i < 10; ++i) game.tick(clock += 0.5);
    // C standing at the signal at 1300 m (its head at 700 m): the route
    // from it cancelled, its junction held 3 minutes whatever C's speed.
    const auto c = game.add_train(new_train(car, 1, 700.0, 103), error);
    check(c.has_value(), "train C at the signal at 1300 m: " + error);
    game.tick(clock += 0.5);
    const auto again = game.set_free_route(from_far, result);
    check(again.has_value(), "the route from the signal at 1300 m again: " + result);
    if (again && c) {
        check(game.cancel_free_route(*again, result) && result.find("approaches") != std::string::npos, "cancelled: " + result);
        const auto at_far = game.releasing_routes();
        check(at_far.size() == 1 && at_far[0].train == *c && !at_far[0].quick && at_far[0].left > 170.0,
              "C at its signal, standing: its junction held 3 minutes");
    }
}

// A station's exit onto a stretch, then a 4 km line: end 10 - [1: 4000 m,
// along +z] - end 11. Signal items facing along it: 0 at 1500 m and 1 at
// 2500 m on the stretch, 2 at 3600 m the next station's home signal.
std::unique_ptr<simulation::TrackNetwork> stretch_track() {
    std::string sections = "TrVectorSections ( 40 ";
    for (int i = 0; i < 40; ++i) sections += section(0, i * 100.0);
    sections += ") ";
    const std::string nodes = "TrackNode ( 1 TrVectorNode ( " + sections + "TrItemRefs ( 3 TrItemRef ( 0 ) TrItemRef ( 1 ) TrItemRef ( 2 ) ) ) TrPins ( 1 1 " +
                              pin(10, 1) + pin(11, 1) + ") )\n" +
                              "TrackNode ( 10 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 " + pin(1, 1) + ") )\n" +
                              "TrackNode ( 11 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 " + pin(1, 0) + ") )\n";
    const std::string items = "SignalItem ( TrItemId ( 0 ) TrItemSData ( 1500 00000002 ) TrSignalType ( 00000000 0 0 TestHead ) )\n"
                              "SignalItem ( TrItemId ( 1 ) TrItemSData ( 2500 00000002 ) TrSignalType ( 00000000 0 0 TestHead ) )\n"
                              "SignalItem ( TrItemId ( 2 ) TrItemSData ( 3600 00000002 ) TrSignalType ( 00000000 0 0 TestHead ) )\n";
    const std::string tdb =
        "SIMISA@@@@@@@@@@JINX0T0t______\nTrackDB ( Serial ( 1 ) TrackNodes ( 11\n" + nodes + ") TrItemTable ( 3\n" + items + ") )\n";
    auto library = formats::parse_track_sections(sections_text);
    auto db = formats::parse_track_database(tdb);
    check(library.ok() && db.ok(), "the stretch's track parses");
    return std::make_unique<simulation::TrackNetwork>(std::move(db), std::move(library));
}

// A station route onto a stretch whose signals that way only a route opens
// (testers 2026-12-21: Novokuznetsk's Тальжино — Томусинская, track 2 run
// the wrong way; the route database leaves the wrong way's signals manual):
// the train's route of the segment goes on over the stretch to its far end,
// the next station's route point, its block signals open, the next
// station's home signal not; whether or not the next station's reception
// is queued, held back or cancelled. Where they work by themselves
// (automatic block, the right way) the route ends at the segment's end as
// before.
void wrong_track_stretch() {
    auto network = stretch_track();
    const auto car = car_definition();
    auto config = std::make_shared<formats::SignalConfig>(formats::parse_signal_config(R"(SIMISA@@@@@@@@@@JINX0G0t______
LightsTab ( 1 LightsTabEntry ( "Red Light" colour ( 255 255 0 0 ) ) )
SignalTypes ( 1
	SignalType ( "TestHead"
		SignalFnType ( NORMAL )
		SignalLights ( 1 SignalLight ( 0 "Red Light" Position ( 0 3 0 ) Radius ( 0.1 ) ) )
		SignalDrawStates ( 2
			SignalDrawState ( 0 "Red" DrawLights ( 1 DrawLight ( 0 ) ) )
			SignalDrawState ( 1 "Green" )
		)
		SignalAspects ( 2
			SignalAspect ( STOP "Red" )
			SignalAspect ( CLEAR_2 "Green" )
		)
	)
)
SignalShapes ( 1
	SignalShape ( "test.s" "Test" SignalSubObjs ( 1 SignalSubObj ( 0 "HEAD" "Head" SigSubType ( SIGNAL_HEAD ) SigSubSType ( "TestHead" ) ) ) )
)
ScriptFiles ( ScriptFile ( sigscr.dat ) )
))"));
    auto scripts = std::make_shared<formats::SignalScriptFile>(formats::compile_signal_scripts(R"(  header line padding for the 32-character start of the search
SCRIPT TestHead
	extern float state;
	extern float draw_state;
	extern float def_draw_state ();
	state = SIGASP_STOP;
	draw_state = def_draw_state (state);
)", config.get()));
    std::vector<formats::WorldObjectPlacement> placements;
    for (std::uint32_t i = 0; i < 3; ++i) {
        formats::WorldObjectPlacement placement{.kind = formats::WorldObjectKind::signal, .uid = i, .shape_file = "test.s"};
        placement.signal_units.push_back({.sub_object = 0, .track_item = i});
        placements.push_back(placement);
    }
    simulation::SignalSystem signals(*network, config, scripts, placements);
    // As the server runs them: units, every one manual (no route database).
    signals.set_dispatched(true);
    check(config->ok() && signals.heads().size() == 3 && signals.stats().unplaced == 0 && signals.unit_count() == 3, "the stretch's three signals placed");
    // Station A: from point T (200 m) to its exit X (1000 m), which leads
    // onto the stretch the wrong way; station B: from its point Y (3500 m,
    // before its home signal) to Z.
    formats::RouteDatabase db;
    const auto point = [](const char* name, const char* station, const std::uint32_t flags, const double z) {
        formats::RoutePoint p{.name = name, .type = 1, .flags = flags, .station = station};
        p.point1.position = {.x = 0.0, .z = z};
        return p;
    };
    db.points = {point("T", "A", 0, 200.0), point("X", "A", server::point_flag::wrong_way | server::point_flag::stretch, 1000.0),
                 point("Y", "B", server::point_flag::stretch, 3500.0), point("Z", "B", 0, 3900.0)};
    db.routes = {{.id = 1, .name = "T => X", .station = "A", .start = "T", .end = "X"},
                 {.id = 2, .name = "Y => Z", .station = "B", .start = "Y", .end = "Z"}};
    db.paths = {{.route = 1, .priority = 1}, {.route = 2, .priority = 1}};
    const auto routes = server::StationRoutes::build(*network, db);
    check(routes.paths().size() == 2 && routes.paths()[0].forward && routes.paths()[1].forward, "both station routes laid: " + routes.summary());
    if (routes.paths().size() != 2 || !routes.paths()[0].forward || !routes.paths()[1].forward) return;

    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.consoles = true;
    server::GameServer game(rec, options, *network, &signals);
    game.set_station_routes(&routes);
    std::string error;
    double now = 0.0;
    game.tick(now);
    // The train's head at 150 m, before T, facing the stretch.
    check(game.add_train(new_train(car, 1, 150.0, 2001), error) == 1u, "a train at station A: " + error);
    game.tick(now += 0.05);
    const auto mode = [&](const std::uint32_t item) {
        const auto unit = signals.unit_of_item(item);
        return unit ? signals.unit_mode(*unit) : simulation::UnitMode::manual;
    };
    const auto route_length = [&] {
        const auto leg = game.route_leg(1);
        return leg ? leg->length() : 0.0;
    };
    const auto steps = [&] {
        for (int i = 0; i < 4; ++i) game.tick(now += 0.05);
    };
    using simulation::UnitMode;

    // The exit alone: on over the stretch to Y, its two signals open, B's
    // home signal shut (before: the route ended at X, 850 m, both shut).
    const auto exit = game.add_segment({.train = 1, .route = 1}, error);
    check(exit.has_value(), "the exit onto the stretch queued: " + error);
    steps();
    auto list = game.segments();
    check(list.size() == 1 && list[0].state == 1, "the exit set");
    check(std::abs(route_length() - 3350.0) < 5.0, "the train's route goes on over the stretch to its far end: " + std::to_string(route_length()) + " m");
    check(mode(0) == UnitMode::open && mode(1) == UnitMode::open, "the stretch's signals open, as a block the right way works");
    check(mode(2) == UnitMode::manual, "the next station's home signal stays shut (its own route opens it)");
    // The reception at B queued, the exit holding it: it waits, the stretch
    // stays open.
    check(game.cancel_segment(*exit, error), "the exit cancelled: " + error);
    steps();
    check(mode(0) == UnitMode::manual && mode(1) == UnitMode::manual && !game.route_leg(1), "cancelled: the stretch shut, no route");
    const auto held = game.add_segment({.train = 1, .route = 1, .hold = true}, error);
    const auto reception = game.add_segment({.train = 1, .route = 2}, error);
    check(held && reception, "the exit holding the next and B's reception queued: " + error);
    steps();
    list = game.segments();
    check(list.size() == 2 && list[0].state == 1 && list[1].state == 0 && list[1].waits_kind == 2, "the reception waits for the exit");
    check(std::abs(route_length() - 3350.0) < 5.0 && mode(0) == UnitMode::open && mode(1) == UnitMode::open && mode(2) == UnitMode::manual,
          "the stretch open all the same: " + std::to_string(route_length()) + " m");
    // Not held: the reception set, the route to Z, B's home signal open;
    // the reception cancelled, back to the stretch's far end.
    check(game.cancel_segment(*reception, error) && game.cancel_segment(*held, error), "both cancelled: " + error);
    steps();
    const auto exit_again = game.add_segment({.train = 1, .route = 1}, error);
    const auto reception_again = game.add_segment({.train = 1, .route = 2}, error);
    check(exit_again && reception_again, "the exit and the reception queued: " + error);
    steps();
    check(std::abs(route_length() - 3750.0) < 5.0 && mode(0) == UnitMode::open && mode(1) == UnitMode::open && mode(2) == UnitMode::open,
          "both set: the route to Z, every signal on it open: " + std::to_string(route_length()) + " m");
    check(game.cancel_segment(*reception_again, error), "the reception cancelled: " + error);
    steps();
    check(std::abs(route_length() - 3350.0) < 5.0 && mode(0) == UnitMode::open && mode(1) == UnitMode::open && mode(2) == UnitMode::manual,
          "laid again over the stretch to its far end, B's home signal shut again: " + std::to_string(route_length()) + " m");
    check(game.cancel_segment(*exit_again, error), "the exit cancelled: " + error);
    steps();
    // The stretch's signals automatic block that way (the right way's): the
    // route ends at the exit, as before.
    check(game.control_signal(0, server::GameServer::SignalAction::automatic, error) &&
              game.control_signal(1, server::GameServer::SignalAction::automatic, error),
          "the stretch's signals automatic block: " + error);
    check(game.add_segment({.train = 1, .route = 1}, error).has_value(), "the exit queued again: " + error);
    steps();
    check(std::abs(route_length() - 850.0) < 5.0 && mode(2) == UnitMode::manual,
          "a stretch whose block works by itself: the route ends at the exit: " + std::to_string(route_length()) + " m");
}

// Protocol v2 (docs/net.md, "Protocol v2"): the hello and its refusals,
// the trains' structures with lasting car numbers, train numbers never
// given twice, one writer per train, pings and the silent closed.
// Protocol v2 revision 3's mods' messages and the forms (forms.hpp): a
// player of revision 3 gets them, one of revision 2 none; his clicks come
// back to their form's owner, held to their rate and size and to his own
// forms; his forms closed when he goes.
void mods_messages() {
    namespace v2 = net::v2;
    using v2::MessageType;
    auto network = switch_track();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    options.counts = {20, 0, 1, 2};
    options.protocol = 2;
    server::GameServer game(rec, options, *network, nullptr);
    game.tick(0.0);
    const auto type = [](const MessageType m) { return static_cast<std::uint32_t>(m); };
    std::vector<std::pair<std::uint32_t, std::uint32_t>> handled; // user, type
    game.set_mods_handler([&handled](const std::uint32_t user, const std::uint32_t t, net::ByteView) { handled.emplace_back(user, t); });
    game.connected(1, "127.0.0.1:1");
    game.received_message(1, type(MessageType::hello), v2::encode(v2::Hello{.program = "test", .nick = "Ann"}));
    game.connected(2, "127.0.0.1:2");
    game.received_message(2, type(MessageType::hello), v2::encode(v2::Hello{.oldest = 1, .newest = 2, .program = "old", .nick = "Bob"}));
    std::uint32_t ann = 0, bob = 0;
    for (const auto& u : game.users()) {
        if (u.nick == "Ann") ann = u.id;
        if (u.nick == "Bob") bob = u.id;
    }
    check(ann != 0 && bob != 0, "mods' messages: Ann and Bob in");
    const auto body = v2::encode(v2::ModEvent{.name = "m/x", .body = "1"});
    rec.messages.clear();
    check(game.send_mods_message(ann, type(MessageType::mod_event), body) && !game.send_mods_message(bob, type(MessageType::mod_event), body) &&
              !game.send_mods_message(999, type(MessageType::mod_event), body),
          "mods' messages: to revision 3 only");
    check(rec.messages[1].size() == 1 && rec.messages[1][0].type == type(MessageType::mod_event) && rec.messages[2].empty(), "mods' messages: Ann's sent");
    game.received_message(1, type(MessageType::mod_ask), v2::encode(v2::ModAsk{.id = "m", .hash = std::string(32, 'a')}));
    game.received_message(2, type(MessageType::mod_ask), v2::encode(v2::ModAsk{.id = "m", .hash = std::string(32, 'a')}));
    check(handled.size() == 1 && handled[0] == std::pair{ann, type(MessageType::mod_ask)}, "mods' messages: Ann's to the handler, Bob's (revision 2) not");

    // Forms: opened at Ann; not at Bob (his openRTS shows none).
    server::FormService forms([&game](const std::uint32_t user, const std::uint32_t t, const net::Bytes& b) { return game.send_mods_message(user, t, b); });
    std::string error;
    core::json5::Value model{.kind = core::json5::Kind::object};
    model.members.emplace_back("Track", core::json5::Value{.kind = core::json5::Kind::number, .number = 2});
    rec.messages.clear();
    const auto form = forms.open({.player = ann, .mod = "m", .source = "client/f.rml", .title = "Бланк", .document = "<rml/>", .model = model}, error);
    check(form != 0 && rec.messages[1].size() == 1 && rec.messages[1][0].type == type(MessageType::form_open), "forms: opened at Ann: " + error);
    if (!rec.messages[1].empty()) {
        const auto open = v2::decode_form_open(rec.messages[1][0].body);
        check(open && open->form == form && open->title == "Бланк" && open->model.find("Track") != std::string::npos, "forms: form_open read");
    }
    check(forms.open({.player = bob, .document = "<rml/>"}, error) == 0 && !error.empty(), "forms: none at Bob: " + error);
    std::vector<mods::FormReply> own;
    const auto own_form = forms.open_own({.player = ann, .title = "ДУ-61", .document = "<rml/>"}, [&own](const mods::FormReply& r) { own.push_back(r); }, error);
    check(own_form != 0, "forms: the server's own form opened");
    // Ann's click: to the mod's replies; on the server's own: to its function.
    double now = 1.0;
    check(forms.received(ann, type(MessageType::form_event),
                         v2::encode(v2::FormEvent{.form = form, .name = "accept", .value = "1", .values = {{"track", "3"}}}), now),
          "forms: form_event taken");
    (void)forms.received(ann, type(MessageType::form_event), v2::encode(v2::FormEvent{.form = own_form, .name = "got"}), now);
    auto replies = forms.take();
    check(replies.size() == 1 && replies[0].form == form && replies[0].player == ann && replies[0].name == "accept" && replies[0].values.size() == 1 &&
              own.size() == 1 && own[0].name == "got",
          "forms: the clicks to their owners");
    // Not his: Bob's click on Ann's form dropped; over the rate dropped; too big dropped.
    (void)forms.received(bob, type(MessageType::form_event), v2::encode(v2::FormEvent{.form = form, .name = "accept"}), now);
    for (int i = 0; i < 100; ++i) (void)forms.received(ann, type(MessageType::form_event), v2::encode(v2::FormEvent{.form = form, .name = "spam"}), now);
    (void)forms.received(ann, type(MessageType::form_event), v2::encode(v2::FormEvent{.form = form, .name = "big", .value = std::string(5000, 'x')}),
                         now + 10.0);
    replies = forms.take();
    check(replies.size() <= 20 && forms.dropped() >= 81, "forms: not his, over 20 a second, too big: dropped (" + std::to_string(replies.size()) + " taken)");
    // The model changed; the form closed by its owner; by the player; his gone.
    rec.messages.clear();
    forms.set_model(form, model);
    forms.close(form);
    check(rec.messages[1].size() == 2 && rec.messages[1][0].type == type(MessageType::form_model) && rec.messages[1][1].type == type(MessageType::form_close),
          "forms: form_model, form_close to Ann");
    const auto second = forms.open({.player = ann, .document = "<rml/>"}, error);
    (void)forms.received(ann, type(MessageType::form_closed), v2::encode(v2::FormClosed{.form = second}), now + 20.0);
    replies = forms.take();
    check(replies.size() == 1 && replies[0].closed && replies[0].form == second, "forms: closed by the player: told");
    forms.user_left(ann);
    check(own.size() == 2 && own[1].closed && forms.open_count() == 0, "forms: Ann gone: her forms closed, told");
    // At most 32 forms at a player.
    std::size_t opened = 0;
    for (int i = 0; i < 40; ++i) opened += forms.open({.player = ann, .document = "<rml/>"}, error) != 0 ? 1 : 0;
    check(opened == server::FormService::player_forms, "forms: 32 at a player at most: " + std::to_string(opened));
}

void protocol_v2() {
    namespace v2 = net::v2;
    using v2::MessageType;
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    options.counts = {20, 0, 1, 2};
    options.protocol = 2;
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    double now = 0.0;
    game.tick(now);
    const auto type = [](const MessageType m) { return static_cast<std::uint32_t>(m); };
    const auto hello = [](const std::string& nick) { return v2::encode(v2::Hello{.program = "test", .nick = nick}); };
    // The messages of a type a connection got since the last call; all of them taken.
    const auto take_messages = [&](const server::ConnectionId c, const MessageType m) {
        std::vector<v2::Message> got;
        for (auto& message : rec.messages[c])
            if (message.type == static_cast<std::uint32_t>(m)) got.push_back(std::move(message));
        rec.messages[c].clear();
        return got;
    };
    const auto user = [&](const std::string& nick) -> std::optional<server::UserSummary> {
        for (const auto& u : game.users())
            if (u.nick == nick) return u;
        return std::nullopt;
    };

    // The hello: welcomed; the first message not a hello, no common
    // revision, an RTS login: refused and closed.
    game.connected(1, "127.0.0.1:1");
    game.received_message(1, type(MessageType::hello), hello("Ann"));
    {
        const auto got = take_messages(1, MessageType::welcome);
        const auto w = got.size() == 1 ? v2::decode_welcome(got[0].body) : std::nullopt;
        check(w && w->revision == v2::revision && w->route == "testroute" && w->counts[3] == 2 && w->largest_frame == server::client_frame_limit &&
                  w->silence_ms == 45000 && !rec.closed.contains(1),
              "v2: Ann's hello welcomed (the server's silence limit in it)");
        const auto ann = user("Ann");
        check(ann && ann->v2 && ann->program == "test", "v2: Ann a protocol 2 user");
    }
    game.connected(2, "127.0.0.1:2");
    game.received_message(2, type(MessageType::ping), v2::encode(v2::Ping{.sequence = 1}));
    {
        const auto got = take_messages(2, MessageType::refuse);
        const auto r = got.size() == 1 ? v2::decode_refuse(got[0].body) : std::nullopt;
        check(r && r->reason == v2::RefuseReason::not_a_hello && rec.closed.contains(2), "v2: a ping first: refused, closed");
    }
    game.connected(3, "127.0.0.1:3");
    game.received_message(3, type(MessageType::hello), v2::encode(v2::Hello{.oldest = 8, .newest = 9, .nick = "Future"}));
    {
        const auto got = take_messages(3, MessageType::refuse);
        const auto r = got.size() == 1 ? v2::decode_refuse(got[0].body) : std::nullopt;
        check(r && r->reason == v2::RefuseReason::revision && r->oldest == v2::oldest_revision && r->newest == v2::revision &&
                  rec.closed.contains(3),
              "v2: revisions 8 to 9: refused with the server's range");
    }
    game.connected(4, "127.0.0.1:4");
    game.received(4, P(Package::login), login(u"Old"));
    check(rec.out[4] == net::Bytes{0x05, 0x47} && rec.closed.contains(4), "v2: an RTS login on a protocol 2 server: 0x4705, closed");

    // A train for Ann: its structure comes with the world, each car with
    // its own lasting number.
    const auto a = game.add_train(new_train(car, 1, 45.0, 101), error);
    check(a.has_value(), "v2: train placed: " + error);
    check(a && game.assign(*a, "Ann", error), "v2: train to Ann: " + error);
    game.tick(now += 0.1);
    check(take_messages(1, MessageType::train_structure).empty(), "v2: no structures before the world");
    rec.out[1].clear();
    game.received(1, P(Package::snapshot), {});
    std::vector<v2::StructureCar> cars;
    {
        // Revision 3 (step 2): the world as one message, the structures in it.
        check(rec.out[1].empty(), "v2: revision 3: none of the world in packages of its own");
        const auto got = take_messages(1, MessageType::world);
        const auto w = got.size() == 1 ? v2::decode_world(got[0].body) : std::nullopt;
        const auto* s = w && w->structures.size() == 1 ? &w->structures[0] : nullptr;
        if (s) cars = s->cars;
        std::set<v2::CarId> distinct;
        for (const auto& c : cars) distinct.insert(c.id);
        check(s && a && v2::value(s->train) == *a && s->version == 1 && !cars.empty() && distinct.size() == cars.size() &&
                  !distinct.contains(v2::CarId::none),
              "v2: the world brings the train's structure, version 1, lasting car numbers");
        check(w && w->server_us != 0 && w->packages.size() >= 2 && w->packages.front().id == P(Package::login) && w->packages.front().body.empty() &&
                  w->packages.back().id == P(Package::snapshot),
              "v2: the world's packages from the empty login to 0x4608, its time the server's clock");
    }
    // A second player, Bob, with the world: a new train comes as a
    // structure; one taken off goes as train_gone; a number never twice.
    game.connected(5, "127.0.0.1:5");
    game.received_message(5, type(MessageType::hello), hello("Bob"));
    const auto b = game.add_train(new_train(car, 2, 60.0, 102), error);
    check(b && game.assign(*b, "Bob", error), "v2: train for Bob: " + error);
    game.received(5, P(Package::snapshot), {});
    {
        // The train given a moment ago is in it too (published first).
        const auto got = take_messages(5, MessageType::world);
        const auto w = got.size() == 1 ? v2::decode_world(got[0].body) : std::nullopt;
        check(w && w->structures.size() == 2, "v2: Bob gets both trains' structures with the world");
    }
    {
        const auto got = take_messages(1, MessageType::train_structure);
        const auto s = got.size() == 1 ? v2::decode_train_structure(got[0].body) : std::nullopt;
        check(s && b && v2::value(s->train) == *b, "v2: Ann gets the new train's structure");
        bool overlap = false;
        for (const auto& c : s ? s->cars : std::vector<v2::StructureCar>{})
            for (const auto& mine : cars) overlap = overlap || c.id == mine.id;
        check(!overlap, "v2: its cars' numbers not Ann's cars'");
    }
    // One writer: Bob's train_pos for Ann's train dropped and counted.
    {
        net::TrainPos pos;
        pos.node = 1;
        pos.offset = 18.0f;
        pos.speed = 2.0f;
        pos.cars = {{24.0, 2.0f, 0.0f}, {8.0, 2.0f, 0.0f}};
        rec.out[1].clear();
        game.received(5, P(Package::train_pos), net::encode_train_pos(*a, pos));
        check(!has(take(rec, 1), P(Package::train_pos)), "v2: Bob's train_pos for Ann's train not relayed");
        const auto bob = user("Bob");
        check(bob && bob->refused == 1, "v2: and counted as refused");
    }
    // Asked again: the structure; an unknown train: train_gone.
    game.received_message(1, type(MessageType::structure_ask), v2::encode(v2::StructureAsk{.trains = {static_cast<v2::TrainId>(*a), static_cast<v2::TrainId>(77)}}));
    check(take_messages(1, MessageType::train_structure).size() == 1 && rec.messages[1].empty(), "v2: asked again: the structure");
    game.received_message(1, type(MessageType::structure_ask), v2::encode(v2::StructureAsk{.trains = {static_cast<v2::TrainId>(77)}}));
    check(take_messages(1, MessageType::train_gone).size() == 1, "v2: an unknown train asked: train_gone");
    check(game.remove_train(*b, error), "v2: Bob's train taken off: " + error);
    game.tick(now += 0.1);
    {
        const auto got = take_messages(1, MessageType::train_gone);
        const auto gone = got.size() == 1 ? v2::decode_train_gone(got[0].body) : std::nullopt;
        check(gone && v2::value(gone->train) == *b && gone->version == 1, "v2: the train taken off: train_gone with its last version");
    }
    const auto c = game.add_train(new_train(car, 2, 60.0, 103), error);
    check(c && b && *c > *b, "v2: a new train gets a new number, not the freed one");

    // The keep-alive: pings every 2 s, the pong's round trip, a digest
    // every 5 s; nothing heard for 15 s: goodbye, closed.
    rec.messages[1].clear();
    rec.messages[5].clear();
    game.tick(now += 2.5);
    {
        const auto got = take_messages(1, MessageType::ping);
        const auto ping = got.size() == 1 ? v2::decode_ping(got[0].body) : std::nullopt;
        check(ping.has_value(), "v2: a ping after 2 s");
        if (ping) {
            game.received_message(1, type(MessageType::pong), v2::encode(v2::Pong{.sequence = ping->sequence, .sent_us = ping->sent_us}));
            const auto ann = user("Ann");
            check(ann && ann->round_trip_ms >= 0.0, "v2: the pong gives the round trip");
        }
    }
    game.tick(now += 3.0);
    {
        bool digest = false;
        for (const auto& m : rec.messages[1]) {
            if (m.type != type(MessageType::structure_digest)) continue;
            const auto d = v2::decode_structure_digest(m.body);
            digest = d && d->trains.size() == 2 && d->versions.size() == 2;
        }
        check(digest, "v2: the digest names both trains");
        rec.messages[1].clear();
    }
    // Ann keeps talking, Bob is silent: 15 s are no reason any more
    // (2026-12-20: the event's players dropped by a few seconds of loss), 45 s are.
    for (int i = 0; i < 4; ++i) {
        game.received(1, P(Package::player_pos), player_pos());
        game.tick(now += 3.0);
    }
    check(!rec.closed.contains(5) && take_messages(5, MessageType::bye).empty(), "v2: Bob silent 15 s: still on (the limit is 45 s)");
    (void)game.take_log();
    for (int i = 0; i < 10; ++i) {
        game.received(1, P(Package::player_pos), player_pos());
        game.tick(now += 3.0);
    }
    {
        const auto got = take_messages(5, MessageType::bye);
        const auto bye = got.size() == 1 ? v2::decode_bye(got[0].body) : std::nullopt;
        check(bye && bye->reason == v2::ByeReason::timed_out && rec.closed.contains(5), "v2: Bob silent 45 s: goodbye, closed");
        check(bye && bye->text.find("45") != std::string::npos, "v2: the goodbye names the limit (" + (bye ? bye->text : std::string()) + ")");
        check(!rec.closed.contains(1), "v2: Ann stays");
    }
    // Let go once: what still comes from Bob is not read, the journal says
    // it once however long his closed() takes (the event: every 15 s).
    for (int i = 0; i < 10; ++i) {
        game.received(5, P(Package::player_pos), player_pos());
        game.received(1, P(Package::player_pos), player_pos());
        game.tick(now += 15.0);
    }
    {
        std::size_t said = 0;
        for (const auto& line : game.take_log()) said += line.find("user Bob: nothing heard") != std::string::npos ? 1 : 0;
        check(said == 1 && take_messages(5, MessageType::bye).empty(), "v2: Bob's silence told once (" + std::to_string(said) + ")");
    }
    // A kick says goodbye first.
    check(game.kick("Ann", error), "v2: Ann kicked: " + error);
    {
        const auto got = take_messages(1, MessageType::bye);
        const auto bye = got.size() == 1 ? v2::decode_bye(got[0].body) : std::nullopt;
        check(bye && bye->reason == v2::ByeReason::kicked && rec.closed.contains(1), "v2: the kick: goodbye, closed");
    }
    // The server stops: the v2 users told.
    game.closed(1);
    game.closed(5);
    game.connected(6, "127.0.0.1:6");
    game.received_message(6, type(MessageType::hello), hello("Cy"));
    rec.messages[6].clear();
    const auto farewell_count = game.farewell();
    check(farewell_count == 1, "v2: the stop tells one user (" + std::to_string(farewell_count) + ")");
    {
        const auto got = take_messages(6, MessageType::bye);
        const auto bye = got.size() == 1 ? v2::decode_bye(got[0].body) : std::nullopt;
        check(bye && bye->reason == v2::ByeReason::server_stops && rec.closed.contains(6), "v2: the stop: goodbye, closed");
    }
}

// Protocol v2 step 2 (revision 3; docs/net.md, "The world and the clock"):
// the server keeps each train's looks as they go out; a joiner of revision
// 3 gets the world as one message with the trains' structures and looks,
// and his openRTS's ask for a look is answered from what the server keeps
// all the same (the user, 2026-12-18: a resync is answered), once in 2 s a
// train, one asked sooner once that is up; an older joiner gets the world
// as before and his ask is answered by the server from what it keeps, its
// owner not asked, while the looks are whole; once
// the train's cars change they are not, and its owner is asked again. A
// player's motion goes on with the server's time, its spacing the sender's.
void world_for_joiners() {
    namespace v2 = net::v2;
    using v2::MessageType;
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    options.protocol = 2;
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    double now = 0.0;
    game.tick(now);
    const auto type = [](const MessageType m) { return static_cast<std::uint32_t>(m); };
    const auto join = [&](const server::ConnectionId c, const std::string& nick, const std::uint32_t newest) {
        game.connected(c, "127.0.0.1:" + std::to_string(c));
        game.received_message(c, type(MessageType::hello), v2::encode(v2::Hello{.oldest = 1, .newest = newest, .program = "test", .nick = nick}));
        game.received(c, P(Package::openrts_hello), net::encode_openrts_hello(net::openrts_player_features));
    };
    const auto take_messages = [&](const server::ConnectionId c, const MessageType m) {
        std::vector<v2::Message> got;
        for (auto& message : rec.messages[c])
            if (message.type == static_cast<std::uint32_t>(m)) got.push_back(std::move(message));
        rec.messages[c].clear();
        return got;
    };
    const auto count = [](const std::vector<Got>& got, const std::uint16_t id) {
        return static_cast<std::size_t>(std::count_if(got.begin(), got.end(), [&](const Got& g) { return g.id == id; }));
    };
    join(1, "Ann", v2::revision);
    const auto a = game.add_train(new_train(car, 1, 45.0, 101), error);
    check(a && game.assign(*a, "Ann", error), "world: Ann's train: " + error);
    if (!a) return;
    game.received(1, P(Package::snapshot), {});
    game.tick(now += 0.1);
    // Ann's openRTS sends her train's looks: the server keeps them. One
    // car's view of two: not whole yet.
    const auto view = [&](const std::uint32_t c, const std::uint8_t lit) {
        game.received(1, P(Package::openrts_car_view), net::encode_openrts_car_view({.train = *a, .car = c, .lights = {lit, 0}, .streams = {2}}));
    };
    view(0, 1);
    join(2, "Bob", 2);
    game.received(2, P(Package::snapshot), {});
    rec.out[1].clear();
    rec.out[2].clear();
    rec.messages[2].clear();
    game.received(2, P(Package::state_request), net::encode_state_request(2, *a));
    check(count(take(rec, 1), P(Package::state_request)) == 1 && take(rec, 2).empty(), "world: one car's view of two kept: Ann asked for the look");
    view(1, 0);
    net::CarLook look{.train = *a, .car = 0, .kind = 1, .pantographs = 2};
    game.received(1, P(Package::car_state), net::encode_car_state(look));
    game.received(1, P(Package::sound_values), net::encode_sound_values({.train = *a, .car = 0, .vars = {1.0f, 2.0f}}));
    game.received(1, P(Package::openrts_doors), net::encode_openrts_doors({.train = *a, .groups = {1, 0}}));
    // Cy (revision 3) joins: the world as one message, the looks in it.
    join(3, "Cy", v2::revision);
    rec.out[3].clear();
    game.received(3, P(Package::snapshot), {});
    {
        check(take(rec, 3).empty(), "world: revision 3: nothing in packages of its own");
        const auto got = take_messages(3, MessageType::world);
        const auto w = got.size() == 1 ? v2::decode_world(got[0].body) : std::nullopt;
        std::size_t views = 0, wholes = 0, states = 0, values = 0, doors = 0;
        bool weather = false, clock = false, effects = false;
        for (const auto& l : w ? w->looks : std::vector<v2::Legacy>{}) {
            if (l.id == P(Package::openrts_car_view)) {
                ++views;
                if (const auto v = net::decode_openrts_car_view(l.body); v && v->whole && v->train == *a) ++wholes;
            }
            states += l.id == P(Package::car_state) ? 1 : 0;
            values += l.id == P(Package::sound_values) ? 1 : 0;
            doors += l.id == P(Package::openrts_doors) ? 1 : 0;
        }
        for (const auto& p : w ? w->packages : std::vector<v2::Legacy>{}) {
            weather = weather || p.id == P(Package::openrts_weather);
            clock = clock || p.id == P(Package::openrts_clock);
            effects = effects || p.id == P(Package::openrts_weather_effects);
        }
        check(w && w->structures.size() == 1 && weather && clock && effects,
              "world: one message: the snapshot, the weather, the clock and the weather's effects, the structure");
        check(views == 2 && wholes == 2 && states == 1 && values == 1 && doors == 1,
              "world: the looks the server keeps in it: both cars' views whole, pantographs, sound, doors");
    }
    // Cy's openRTS asks for the look as it lays the train out: answered from
    // what the server keeps, Ann not asked; again at once: answered once 2 s
    // are up, not dropped.
    rec.out[1].clear();
    rec.out[3].clear();
    game.received(3, P(Package::state_request), net::encode_state_request(2, *a));
    check(count(take(rec, 3), P(Package::openrts_car_view)) == 2 && count(take(rec, 1), P(Package::state_request)) == 0,
          "world: Cy's ask after his world: answered from the server's keeping, Ann not asked");
    rec.out[3].clear();
    game.received(3, P(Package::state_request), net::encode_state_request(2, *a));
    check(count(take(rec, 3), P(Package::openrts_car_view)) == 0, "world: Cy asks again at once: not yet");
    game.tick(now += 2.5);
    check(count(take(rec, 3), P(Package::openrts_car_view)) == 2 && count(take(rec, 1), P(Package::state_request)) == 0,
          "world: ...answered once 2 s are up, Ann still not asked");
    // Bob (revision 2) asks now: the server answers, Ann is not asked.
    rec.out[2].clear();
    game.received(2, P(Package::state_request), net::encode_state_request(2, *a));
    {
        const auto got = take(rec, 2);
        check(count(got, P(Package::openrts_car_view)) == 2 && count(got, P(Package::car_state)) == 1 && count(got, P(Package::sound_values)) == 1 &&
                  count(got, P(Package::openrts_doors)) == 1 && count(take(rec, 1), P(Package::state_request)) == 0,
              "world: Bob's ask answered by the server from the looks it keeps, Ann not asked");
    }
    // The train cut: other cars, the looks forgotten, Ann asked again.
    check(game.cut(*a, 1, error), "world: Ann's train cut: " + error);
    game.tick(now += 2.5); // her last ask 2 s ago and more (one each 2 s)
    rec.out[1].clear();
    rec.out[2].clear();
    game.received(2, P(Package::state_request), net::encode_state_request(2, *a));
    check(count(take(rec, 1), P(Package::state_request)) == 1, "world: its cars changed: the looks forgotten, Ann asked");

    // Ann's motion goes on with the server's time: the first at its
    // arrival, then as far apart as she sent them (a late one does not move
    // it; an early one moves it 0.2 ms at most).
    const auto motion = [&](const std::uint32_t sent_ms, const std::uint64_t arrived_us) -> std::uint64_t {
        rec.out[3].clear();
        net::OpenrtsMotion m{.train = *a, .sent_ms = sent_ms, .node = 1, .offset = 40.0f, .speed = 5.0f};
        game.received(1, P(Package::openrts_train_motion), net::encode_openrts_motion(m), {}, arrived_us);
        for (const auto& g : take(rec, 3))
            if (g.id == P(Package::openrts_train_motion))
                if (const auto back = net::decode_openrts_motion(g.body)) return back->server_us;
        return 0;
    };
    const std::uint64_t t0 = 900'000'000ull;
    const auto s0 = motion(5000, t0);
    const auto s1 = motion(5100, t0 + 130'000);
    const auto s2 = motion(5200, t0 + 160'000);
    check(s0 == t0, "world: a player's motion on the server's clock: the first at its arrival");
    // 10 µs of drift allowed each 0.1 s; the base eased 0.2 ms each 0.1 s.
    check(s1 >= s0 + 100'000 && s1 <= s0 + 100'020 && s2 >= s0 + 199'800 && s2 <= s0 + 200'020,
          "world: then as far apart as sent, eased to the earliest arrivals");
}

// Over real TCP (2026-12-20): the pings handed on (TCP alive), a train's
// sound in one message handed on by the client as packages, a stalled
// client's queue holding one value per key and dropping stale triggers, a
// dropped connection freed at once however its link stands, TLS's bytes
// on the port told once.
void transport_steadiness() {
    namespace v2 = net::v2;
    using v2::MessageType;
    server::TcpServer tcp;
    tcp.set_protocol(2);
    std::string error;
    if (!tcp.listen(0, error, true)) {
        check(false, "steadiness over TCP: listen: " + error);
        return;
    }
    net::LinkProxy proxy;
    if (!proxy.start({.target = "127.0.0.1:" + std::to_string(tcp.port())}, error)) {
        check(false, "steadiness over TCP: the proxy: " + error);
        return;
    }
    std::mutex mutex;
    std::vector<server::NetEvent> seen;
    std::atomic<bool> done = false;
    std::thread pump([&] {
        while (!done) {
            for (auto& e : tcp.take_events()) {
                if (e.kind == server::NetEvent::Kind::message && e.type == static_cast<std::uint32_t>(MessageType::hello)) {
                    tcp.send_message(e.connection, static_cast<std::uint32_t>(MessageType::welcome),
                                     v2::encode(v2::Welcome{.revision = v2::revision, .user = 1, .route = "testroute", .silence_ms = 60000}));
                }
                std::lock_guard lock(mutex);
                seen.push_back(std::move(e));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    const auto events = [&](const server::NetEvent::Kind kind) {
        std::lock_guard lock(mutex);
        std::vector<server::NetEvent> out;
        for (const auto& e : seen)
            if (e.kind == kind) out.push_back(e);
        return out;
    };
    const auto wait_for = [&](const auto& ready, const double seconds) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (!ready() && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return ready();
    };
    struct Stop {
        std::atomic<bool>& done;
        std::thread& pump;
        ~Stop() {
            done = true;
            if (pump.joinable()) pump.join();
        }
    } stop{done, pump};

    net::RtsConnection client;
    const auto login = client.connect("127.0.0.1:" + std::to_string(proxy.port()), u"Stall", 5000, false, {}, net::Protocol::v2);
    check(login.ok() && client.revision() == v2::revision, "steadiness over TCP: logged in, revision " + std::to_string(client.revision()));
    check(client.silence_limit_ms() == 60000, "steadiness over TCP: the client waits as long as the server's welcome says");
    if (!login.ok()) return;
    server::ConnectionId id = 0;
    check(wait_for([&] {
              const auto c = events(server::NetEvent::Kind::connected);
              if (!c.empty()) id = c.front().connection;
              return id != 0;
          }, 2.0),
          "steadiness over TCP: told to the game with its first bytes");
    // The client's pings reach the game too (its TCP alive by them).
    check(wait_for([&] {
              for (const auto& e : events(server::NetEvent::Kind::message))
                  if (e.type == static_cast<std::uint32_t>(MessageType::ping)) return true;
              return false;
          }, 3.0),
          "steadiness over TCP: the pings handed on to the game");
    // A train's sound in one message: the client hands it on as a package a car.
    v2::TrainSound sound{.train = 7};
    for (std::uint32_t c = 0; c < 3; ++c) sound.cars.push_back({.car = c, .vars = {static_cast<float>(c) + 0.5f}});
    tcp.send_message(id, static_cast<std::uint32_t>(MessageType::train_sound), v2::encode(sound));
    std::vector<net::ReceivedPackage> got;
    wait_for([&] {
        for (auto& p : client.receive()) got.push_back(std::move(p));
        return got.size() >= 3;
    }, 3.0);
    {
        std::size_t right = 0;
        for (const auto& p : got)
            if (const auto v = p.id == P(Package::sound_values) ? net::decode_sound_values(p.body) : std::nullopt;
                v && v->train == 7 && v->vars[0] == static_cast<float>(v->car) + 0.5f)
                ++right;
        check(right == 3, "steadiness over TCP: a train's sound in one message: a package a car at the client");
    }

    // The client's link stalls (nothing gets up): its queue holds one value
    // per key, the triggers that waited too long go.
    proxy.hold(true, false);
    const net::Bytes filler(10000, 0x55);
    for (int i = 0; i < 4000; ++i) {
        client.send(P(Package::train_names), filler);
        if (i % 100 == 99) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (client.queue_stats().bytes > 2'000'000) break;
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const auto before = client.queue_stats();
    check(before.bytes > 1'000'000, "steadiness over TCP: the stalled client's queue fills (" + std::to_string(before.bytes) + " bytes)");
    for (int round = 0; round < 500; ++round) {
        for (std::uint32_t car = 0; car < 10; ++car) {
            net::SoundValues v{.train = 7, .car = car};
            v.vars[0] = static_cast<float>(round);
            client.send(P(Package::sound_values), net::encode_sound_values(v), ((std::uint64_t{car} << 32) | 7) + 1);
        }
        client.send(P(Package::train_pos), net::Bytes(40, static_cast<std::uint8_t>(round)), 7 + 1);
        client.send(P(Package::player_pos), player_pos(), 1);
    }
    const auto keyed = client.queue_stats();
    check(keyed.packages <= before.packages + 12, "steadiness over TCP: 6 000 keyed values in a stalled queue: one per key (" +
                                                      std::to_string(keyed.packages - before.packages) + " more queued)");
    check(keyed.replaced - before.replaced >= 6000 - 12, "steadiness over TCP: ...the rest replaced");
    client.set_expiry(P(Package::sound_trigger), 100);
    for (int i = 0; i < 50; ++i) client.send(P(Package::sound_trigger), net::Bytes(16, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    client.send(P(Package::train_names), net::Bytes(8, 0x55)); // a new one in: the expired swept
    check(client.queue_stats().expired >= 50, "steadiness over TCP: the triggers that waited too long dropped (" +
                                                  std::to_string(client.queue_stats().expired) + ")");
    // The link moves again: the newest value of each car arrives.
    proxy.hold(false, false);
    check(wait_for([&] { return client.queue_stats().bytes == 0; }, 30.0), "steadiness over TCP: the queue drains once the link moves");
    std::map<std::uint32_t, float> last;
    std::size_t values = 0;
    wait_for([&] {
        last.clear();
        values = 0;
        for (const auto& e : events(server::NetEvent::Kind::package)) {
            if (e.id != P(Package::sound_values)) continue;
            if (const auto v = net::decode_sound_values(e.body)) {
                last[v->car] = v->vars[0];
                ++values;
            }
        }
        return last.size() == 10;
    }, 10.0);
    bool newest = last.size() == 10;
    for (const auto& [car, value] : last) newest = newest && value == 499.0f;
    check(newest && values == 10, "steadiness over TCP: one value a car went, the newest (" + std::to_string(values) + ")");

    // The other way: the client stops reading (nothing gets down); the
    // server's queue to it grows, a drop frees it at once.
    proxy.hold(false, true);
    net::WireWriter big;
    big.frame(P(Package::train_names), net::Bytes(10000, 0x33));
    for (int i = 0; i < 2000; ++i) tcp.send(id, big.data());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const auto stuck = tcp.stats();
    check(stuck.waiting_bytes > 1'000'000, "steadiness over TCP: the server's queue to a stalled client grows (" + std::to_string(stuck.waiting_bytes) + ")");
    const auto dropped_at = std::chrono::steady_clock::now();
    tcp.drop(id, v2::encode(v2::Bye{.reason = v2::ByeReason::timed_out, .text = "test"}), static_cast<std::uint32_t>(MessageType::bye));
    const bool closed = wait_for([&] {
        for (const auto& e : events(server::NetEvent::Kind::closed))
            if (e.connection == id) return true;
        return false;
    }, 5.0);
    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - dropped_at).count();
    check(closed && took < 4.0, "steadiness over TCP: dropped: closed within a few seconds on a stuck link (" + std::to_string(took) + " s)");
    check(wait_for([&] { return tcp.stats().waiting_bytes == 0 && tcp.stats().connections == 0; }, 2.0),
          "steadiness over TCP: ...its queue freed, the connection gone");
    proxy.hold(false, false);

    // TLS's first bytes (https on the port, a scanner): no player; one note
    // in 10 minutes for them all.
    for (int i = 0; i < 3; ++i) {
#ifdef _WIN32
        const SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
        const int s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#endif
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        at.sin_port = htons(tcp.port());
        if (::connect(s, reinterpret_cast<const sockaddr*>(&at), sizeof at) == 0) {
            const std::uint8_t hello[] = {0x16, 0x03, 0x01, 0x02, 0x00, 0x01, 0x00, 0x01, 0xFC, 0x03, 0x03};
            ::send(s, reinterpret_cast<const char*>(hello), sizeof hello, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
#ifdef _WIN32
        closesocket(s);
#else
        ::close(s);
#endif
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    {
        std::size_t https = 0;
        for (const auto& e : events(server::NetEvent::Kind::note)) https += e.why.find("https") != std::string::npos ? 1 : 0;
        std::size_t others = 0;
        for (const auto& e : events(server::NetEvent::Kind::connected)) others += e.connection != id ? 1 : 0;
        check(https == 1 && others == 0, "steadiness over TCP: TLS on the port: one note, no player (" + std::to_string(https) + ", " +
                                             std::to_string(others) + ")");
    }
    client.close();
}

// Over TCP with openRTS's own client: the reply, the assignment, the world;
// by the protocol the server speaks (1: RTS's, the client falls back to
// it; 2: openRTS's v2, its train structures and pings as well).
void over_tcp(const int protocol) {
    const std::string by = protocol == 2 ? " (protocol 2)" : " (RTS's protocol)";
    auto network = switch_track();
    const auto car = car_definition();
    server::TcpServer tcp;
    tcp.set_protocol(protocol);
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
    options.protocol = protocol;
    server::GameServer game(tcp, options, *network, nullptr);
    std::atomic<bool> done = false;
    std::atomic<double> server_round_trip = -1.0; // the player's, as the server measured it
    std::thread pump([&] {
        const auto start = std::chrono::steady_clock::now();
        bool given = false;
        while (!done) {
            for (auto& e : tcp.take_events()) {
                if (e.kind == server::NetEvent::Kind::connected) game.connected(e.connection, e.address);
                if (e.kind == server::NetEvent::Kind::package) game.received(e.connection, e.id, e.body);
                if (e.kind == server::NetEvent::Kind::message) game.received_message(e.connection, e.type, e.body);
                if (e.kind == server::NetEvent::Kind::closed) game.closed(e.connection);
            }
            // The dispatcher gives the player a train once it has logged in.
            for (const auto& u : game.users()) {
                if (u.nick != "Looper" || !u.connected) continue;
                server_round_trip = u.round_trip_ms;
                if (given) continue;
                std::string why;
                if (const auto id = game.add_train(new_train(car, 1, 45.0, 101), why)) game.assign(*id, "Looper", why);
                given = true;
            }
            game.tick(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    const auto address = "127.0.0.1:" + std::to_string(tcp.port());
    if (protocol == 1) {
        // v2 alone to a server of RTS's protocol: refused, said why.
        const auto alone = net::RtsConnection().connect(address, u"Looper", 5000, false, {}, net::Protocol::v2);
        check(!alone.ok() && alone.refused == P(Package::bad_version), "protocol 2 alone to an RTS server: refused" + by);
    } else {
        // RTS's login alone to a v2 server: 0x4705.
        const auto alone = net::RtsConnection().connect(address, u"Looper", 5000, false, {}, net::Protocol::rts);
        check(!alone.ok() && alone.refused == P(Package::bad_version), "RTS's login to a protocol 2 server: 0x4705" + by);
    }
    net::RtsConnection client;
    client.set_program("openRTS test");
    const auto result = client.connect(address, u"Looper", 5000);
    check(result.ok(), "openRTS's client logs in over TCP" + by + ": " + result.error);
    check(result.protocol == protocol && client.protocol() == protocol, "by the server's protocol" + by);
    if (result.ok()) {
        check(result.reply->route == u"testroute" && result.reply->season == 2 && result.reply->counts[0] == 20, "its reply" + by);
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
        check(asked, "the dispatcher's train reaches the player" + by);
        const auto read = net::read_snapshot(world.data());
        check(ended && read.ok() && read.snapshot.trains.size() == 1 && read.snapshot.trains[0].mine(), "the world comes whole with its train" + by);
        if (protocol == 2) {
            // The train's structure after the world; both sides' pings
            // answered within 2.5 s.
            bool structure = false;
            const auto since = std::chrono::steady_clock::now();
            while ((!structure || client.round_trip_ms() < 0.0 || server_round_trip < 0.0) &&
                   std::chrono::steady_clock::now() - since < std::chrono::seconds(6)) {
                for (const auto& m : client.messages()) {
                    if (m.type != static_cast<std::uint32_t>(net::v2::MessageType::train_structure)) continue;
                    const auto s = net::v2::decode_train_structure(m.body);
                    structure = structure || (s && s->version == 1 && s->cars.size() == read.snapshot.trains[0].cars.size());
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            check(structure, "the train's structure comes after the world" + by);
            check(client.round_trip_ms() >= 0.0, "the client's ping answered" + by);
            check(server_round_trip >= 0.0, "the server's ping answered" + by);
            // Revision 3: the world came as one message; the server's clock
            // known from the first pong (one computer, one steady clock: the
            // offset is its error).
            const auto taken = client.world_taken();
            check(taken && taken->structures == 1 && taken->packages >= 2, "the world as one message" + by);
            const auto clock = client.server_clock();
            check(clock.ready && std::llabs(clock.offset_us) <= 5'000 && clock.error_us <= 5'000,
                  "the server's clock within 5 ms on this computer (" + std::to_string(clock.offset_us) + " µs)" + by);
        }
    }
    client.close();
    done = true;
    pump.join();
    tcp.stop();
}

// Bots over a slow link (docs/net.md, "Bots"): 16 headless players log in
// by protocol 2 through a link that holds every byte 30 to 50 ms, come in
// without a train, take the world, hold a train's structure and lose it
// when it is taken off; the pings measured at both ends.
void bots_over_a_slow_link() {
    auto network = switch_track();
    const auto car = car_definition();
    server::TcpServer tcp;
    tcp.set_protocol(2);
    std::string error;
    if (!tcp.listen(0, error, true)) {
        check(false, "bots: listen: " + error);
        return;
    }
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 2);
    options.counts = {20, 0, 0, 0};
    options.protocol = 2;
    server::GameServer game(tcp, options, *network, nullptr);
    std::atomic<bool> done = false;
    std::atomic<int> remove = 0; // 1: take the train off (the pump's), 2: done
    std::atomic<std::size_t> pinged = 0; // users with a round trip
    std::thread pump([&] {
        const auto start = std::chrono::steady_clock::now();
        std::optional<std::uint32_t> train;
        while (!done) {
            for (auto& e : tcp.take_events()) {
                if (e.kind == server::NetEvent::Kind::connected) game.connected(e.connection, e.address);
                if (e.kind == server::NetEvent::Kind::package) game.received(e.connection, e.id, e.body);
                if (e.kind == server::NetEvent::Kind::message) game.received_message(e.connection, e.type, e.body);
                if (e.kind == server::NetEvent::Kind::closed) game.closed(e.connection);
            }
            if (!train) {
                std::string why;
                train = game.add_train(new_train(car, 1, 45.0, 101), why);
            }
            if (remove == 1 && train) {
                std::string why;
                game.remove_train(*train, why);
                remove = 2;
            }
            std::size_t with_ping = 0;
            for (const auto& u : game.users()) with_ping += u.connected && u.round_trip_ms >= 0.0 ? 1 : 0;
            pinged = with_ping;
            game.tick(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    net::LinkProxy link;
    const bool linked = link.start({.target = "127.0.0.1:" + std::to_string(tcp.port()), .delay_ms = 30, .jitter_ms = 20}, error);
    check(linked, "bots: the slow link: " + error);
    if (linked) {
        net::BotSwarm swarm({.address = "127.0.0.1:" + std::to_string(link.port()), .prefix = "bot", .count = 16});
        swarm.start();
        auto r = swarm.report();
        check(r.logged_in == 16 && r.protocol2 == 16 && r.failed == 0, "bots: 16 logged in by protocol 2 through the link");
        const auto wait = [&](const auto& done_when, const int seconds) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
            while (std::chrono::steady_clock::now() < until) {
                swarm.step();
                r = swarm.report();
                if (done_when()) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return false;
        };
        check(wait([&] { return r.in_world == 16 && r.structures == 16; }, 10), "bots: all in the world, each with the train's structure");
        check(wait([&] { return r.ping_median_ms >= 0.0 && pinged == 16; }, 6), "bots: pings answered at both ends");
        check(r.ping_median_ms >= 60.0, "bots: the link's delay in the round trip (" + std::to_string(r.ping_median_ms) + " ms)");
        // Revision 3 (step 2): each took the world as one message; each
        // knows the server's clock, within half its best round trip's width
        // (one computer: the true offset is 0).
        check(r.by_world == 16 && r.join_worst_s >= 0.06 && r.world_bytes > 0,
              "bots: the world as one message to all (" + std::to_string(r.join_worst_s) + " s the slowest)");
        check(r.clock_ready == 16 && r.clock_offset_worst_ms <= 2.0 * r.clock_error_worst_ms + 1.0 && r.clock_error_worst_ms < 60.0,
              "bots: the server's clock through the link: " + std::to_string(r.clock_offset_worst_ms) + " ms off at worst, within " +
                  std::to_string(r.clock_error_worst_ms) + " ms");
        remove = 1;
        check(wait([&] { return r.structures == 0; }, 5), "bots: the train taken off, its structure gone from every bot");
        check(r.gone == 0 && link.connections() == 16, "bots: none lost, 16 connections relayed");
        swarm.stop();
        link.stop();
    }
    done = true;
    pump.join();
    tcp.stop();
}

// Bots as engineers of trains the server runs (protocol v2 step 3, every
// motion on the server), through a slow link: each is given a train, sits
// at its controls, sends its hands; the server's tick is measured, its
// places come back, nothing is refused and nobody is lost. (The test cars
// have no DLLs: the hands go the whole way to the server and do nothing;
// a run with engines: openrts-bots --drive against a server with content.)
void bots_drive_server_trains() {
    auto network = simulation::straight_test_track(4000.0);
    const auto car = car_definition();
    server::TcpServer tcp;
    tcp.set_protocol(2);
    std::string error;
    if (!tcp.listen(0, error, true)) {
        check(false, "bots drive: listen: " + error);
        return;
    }
    constexpr std::size_t count = 8;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 2);
    options.counts = {20, 0, 0, 0};
    options.protocol = 2;
    options.server_runs_trains = true;
    server::GameServer game(tcp, options, *network, nullptr);
    // No route's files: the server runs trains with content only.
    core::Vfs vfs;
    game.set_content(&vfs, {}, nullptr);
    std::atomic<bool> done = false;
    std::atomic<std::size_t> given = 0, run_here = 0;
    std::atomic<std::uint32_t> refused = 0;
    std::atomic<double> worst_tick_ms = 0.0;
    std::thread pump([&] {
        const auto start = std::chrono::steady_clock::now();
        std::set<std::string> served;
        while (!done) {
            for (auto& e : tcp.take_events()) {
                if (e.kind == server::NetEvent::Kind::connected) game.connected(e.connection, e.address);
                if (e.kind == server::NetEvent::Kind::package) game.received(e.connection, e.id, e.body, {.train = e.stamp_train, .version = e.stamp_version});
                if (e.kind == server::NetEvent::Kind::message) game.received_message(e.connection, e.type, e.body);
                if (e.kind == server::NetEvent::Kind::closed) game.closed(e.connection);
            }
            // Each openRTS bot in the game given a train of its own.
            std::uint32_t told = 0;
            for (const auto& u : game.users()) {
                told += u.refused;
                if (!u.connected || !u.openrts || served.contains(u.nick)) continue;
                std::string why;
                const auto id = game.add_train(new_train(car, 1, 100.0 + 120.0 * static_cast<double>(served.size()), 200 + served.size()), why);
                if (id && game.assign(*id, u.nick, why)) {
                    served.insert(u.nick);
                    given = served.size();
                    run_here = run_here + (game.server_runs(*id) ? 1 : 0);
                }
            }
            refused = told;
            const auto before = std::chrono::steady_clock::now();
            game.tick(std::chrono::duration<double>(before - start).count());
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before).count();
            if (ms > worst_tick_ms) worst_tick_ms = ms;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    net::LinkProxy link;
    const bool linked = link.start({.target = "127.0.0.1:" + std::to_string(tcp.port()), .delay_ms = 40, .jitter_ms = 20}, error);
    check(linked, "bots drive: the slow link: " + error);
    if (linked) {
        net::BotSwarm swarm(
            {.address = "127.0.0.1:" + std::to_string(link.port()), .prefix = "eng", .count = count, .drive = true, .hand_every_ms = 100});
        swarm.start();
        auto r = swarm.report();
        const auto wait = [&](const auto& done_when, const int seconds) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
            while (std::chrono::steady_clock::now() < until) {
                swarm.step();
                r = swarm.report();
                if (done_when()) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return false;
        };
        check(wait([&] { return r.driving == count; }, 10) && given == count && run_here == count,
              "bots drive: each given a train the server runs, at its controls (" + std::to_string(r.driving) + " of " +
                  std::to_string(count) + "; given " + std::to_string(given.load()) + ", run by the server " + std::to_string(run_here.load()) + ")");
        const auto hands_before = r.hands;
        worst_tick_ms = 0.0;
        // Three seconds of hands at 10 a second each.
        wait([] { return false; }, 3);
        check(r.hands >= hands_before + count * 20, "bots drive: their hands sent (" + std::to_string(r.hands - hands_before) + ")");
        check(r.own_places >= count, "bots drive: their trains' places came back (" + std::to_string(r.own_places) + ")");
        check(refused == 0, "bots drive: nothing they sent refused");
        check(r.gone == 0 && r.failed == 0 && r.ping_median_ms >= 0.0 && r.ping_worst_ms < 1000.0,
              "bots drive: none lost, pings " + std::to_string(r.ping_median_ms) + " ms median, " + std::to_string(r.ping_worst_ms) + " worst");
        std::cerr << "  bots drive: " << count << " engineers through 40+-20 ms, server tick worst " << worst_tick_ms.load() << " ms, hands "
                  << (r.hands - hands_before) << ", places " << r.own_places << ", ping median " << r.ping_median_ms << " ms\n";
        check(worst_tick_ms < 250.0, "bots drive: the server's tick under 250 ms at worst (" + std::to_string(worst_tick_ms.load()) + ")");
        swarm.stop();
        link.stop();
    }
    done = true;
    pump.join();
    tcp.stop();
    // The trains it runs keep their own state for placements (every 30 s,
    // the first at once): its cars by uid and their state.
    std::size_t kept = 0;
    for (const auto& s : game.standing_trains()) {
        if (s.own_state.size() < 4) continue;
        std::uint32_t size = 0;
        std::memcpy(&size, s.own_state.data(), 4);
        std::string text(size, '\0');
        uLongf length = size;
        if (uncompress(reinterpret_cast<Bytef*>(text.data()), &length, s.own_state.data() + 4, static_cast<uLong>(s.own_state.size() - 4)) == Z_OK &&
            text.rfind("cars=", 0) == 0 && text.find("\nstate=") != std::string::npos)
            ++kept;
    }
    check(kept == count, "bots drive: each train the server ran kept its own state (" + std::to_string(kept) + ")");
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
    // Windows can keep ranges of UDP ports excluded (Hyper-V, WSL): a TCP port
    // the system hands out may have its UDP number refused. Ask for another then.
    std::unique_ptr<server::TcpServer> listening;
    std::string error;
    for (int attempt = 0; attempt < 32; ++attempt) {
        auto candidate = std::make_unique<server::TcpServer>();
        if (!candidate->listen(0, error, true)) {
            check(false, "listen: " + error);
            return;
        }
        const bool both = candidate->datagram_port() == candidate->port();
        listening = std::move(candidate);
        if (both) break;
    }
    auto& tcp = *listening;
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
    const auto data = openrts::tests::test_temp_folder("openrts_server_test");
    std::error_code fs_error;
    std::filesystem::remove_all(data, fs_error);
    // Gone when the test ends, however it ends (its name is the run's own):
    // declared before the route, so removed after the route lets it go.
    struct Clean {
        std::filesystem::path folder;
        ~Clean() {
            std::error_code e;
            std::filesystem::remove_all(folder, e);
        }
    } clean{data};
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
                // Its category and its kept state by the console's commands
                // (testers 2026-12-21).
                if (aside) {
                    bool quit = false;
                    const auto id_text = std::to_string(*aside);
                    const auto category = [&]() -> std::pair<int, bool> {
                        for (const auto& s : game.trains())
                            if (s.id == *aside) return {s.subtype, s.category_by_hand};
                        return {-1, false};
                    };
                    std::cout << "server content: ED9M No. 103's category by its cars: " << category().first << std::endl;
                    const auto freight = server::run_command(game, *route, "category " + id_text + " freight", quit);
                    check(category() == std::pair<int, bool>{2, true}, "the console's category freight: " + freight);
                    const auto automatic = server::run_command(game, *route, "category " + id_text + " auto", quit);
                    check(!category().second, "the console's category auto: " + automatic);
                    check(server::run_command(game, *route, "category " + id_text + " fast", quit).find("usage") != std::string::npos,
                          "a category it has not: its usage");
                    const auto reset = server::run_command(game, *route, "resetstate " + id_text + " on", quit);
                    bool on = false;
                    for (const auto& s : game.standing_trains()) on = on || (s.id == *aside && s.state == 1 && s.own_state.empty());
                    check(!server::is_error_answer(reset) && on, "the console's resetstate on: " + reset);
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
            // The train standing in it (ЭЦ, testers 2026-12-10): held 1
            // minute at most, whatever its speed; free once that is up.
            {
                const auto held = game.releasing_routes();
                check(!held.empty() && std::all_of(held.begin(), held.end(), [&](const auto& r) { return r.train == *id && r.left <= 60.0; }),
                      "the shunting order's junctions held a minute at most, the train standing in it");
                for (int i = 0; i < 125 && !game.releasing_routes().empty(); ++i) game.tick(now += 0.5);
                check(game.releasing_routes().empty(), "a minute on: free");
            }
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
                    // The ED9M at its signal (ЭЦ, testers 2026-12-10): the
                    // route from it held 3 minutes whatever its speed, the
                    // rest the 4 s of a cancel.
                    check(game.cancel_free_route(*number, said) && game.free_routes().empty(), "cancelled with the ED9M standing at its signal: " + said);
                    const auto held = game.releasing_routes();
                    check(!held.empty() && std::all_of(held.begin(), held.end(), [&](const auto& r) {
                              return r.train == *id && (r.quick ? r.left <= 4.0 : r.left > 170.0);
                          }),
                          "held for it: 3 minutes to the next signal, 4 s past it (" + said + ")");
                    for (int i = 0; i < 370 && !game.releasing_routes().empty(); ++i) game.tick(now += 0.5);
                    check(game.releasing_routes().empty(), "3 minutes on: free");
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

// A car's data through the running server (docs/mods-api.md §1.18): the
// example mod car_tuning hears a train appear and sets its cars' values by
// the mods' commands; the server's train reads them, the save keeps them.
void session_car_data(const std::filesystem::path& root) {
    std::string error;
    std::vector<std::string> lines;
    const auto data = openrts::tests::test_temp_folder("openrts_server_car_data_test");
    std::error_code fs_error;
    // The mod as an admin installs it: MODS_OPENRTS/car_tuning of a folder of its own.
    const auto example = std::filesystem::path(OPENRTS_SOURCE_DIR) / "sdk" / "mods" / "examples" / "car_tuning";
    std::filesystem::create_directories(data / "MODS_OPENRTS", fs_error);
    std::filesystem::copy(example, data / "MODS_OPENRTS" / "car_tuning", std::filesystem::copy_options::recursive, fs_error);
    auto s = server::ServerSession::start(
        {.root = root, .route = "Kuban_RTS", .data = data, .port = 0, .local = true, .mods = {"car_tuning"}, .mods_watch = false, .mods_folder = data}, error,
        lines);
    if (!s) {
        std::cout << "server car data: Kuban_RTS not started (" << error << "), skipped\n";
        return;
    }
    check(s->mods() != nullptr, "car data: the session runs the mod");
    if (!s->mods()) return;
    double now = 0.0;
    for (int i = 0; i < 3; ++i) s->step(now += 0.05);
    bool quit = false;
    const auto added = s->command("add \"ED9M-0032 8 vag\" \"Краснодар-1 п.4 (платф) - Староминская п.3 (платф)\"", quit);
    check(added.find("stands at the start") != std::string::npos, "car data: a train put: " + added);
    for (int i = 0; i < 6; ++i) s->step(now += 0.05);
    const auto trains = s->game().trains();
    check(trains.size() == 1, "car data: the train is there");
    if (trains.size() != 1) return;
    const auto train = trains.front().id;
    const auto numbers = s->game().car_numbers(train);
    const auto definitions = s->game().car_definitions(train);
    std::size_t tuned = 0, own = 0;
    std::string sample;
    for (std::size_t i = 0; i < numbers.size(); ++i) {
        const auto set = s->game().car_data_set(numbers[i]);
        if (set != "{}") {
            ++tuned;
            if (sample.empty()) sample = set;
        }
    }
    // A car that has values reads them from a definition of its own.
    std::set<const formats::WagonDefinition*> distinct(definitions.begin(), definitions.end());
    own = distinct.size();
    std::string status;
    for (const auto& m : s->mods()->status()) {
        for (const auto& e : m.errors) status += e.text + "\n";
    }
    check(status.empty(), "car data: the mod runs without errors: " + status);
    check(tuned > 0 && sample.find("break_tension") != std::string::npos, "car data: the mod tuned the train's cars as it appeared: " + std::to_string(tuned) +
                                                                              " of " + std::to_string(numbers.size()) + " " + sample);
    check(own >= tuned, "car data: each tuned car reads its own definition: " + std::to_string(own));
    std::cout << "server car data: " << tuned << " of " << numbers.size() << " cars tuned, e.g. " << sample << "\n";
    // The save keeps them with the cars.
    const auto standing = s->game().standing_trains();
    check(standing.size() == 1 && std::count_if(standing[0].data.begin(), standing[0].data.end(), [](const std::string& d) { return !d.empty(); }) ==
                                      static_cast<std::ptrdiff_t>(tuned),
          "car data: the standing train carries them for a placement");
    s.reset();
    std::filesystem::remove_all(data, fs_error);
}

// The running server as the program and its window have it: the route
// loaded, the port open, console lines, trains and segments on its map.
void session(const std::filesystem::path& root) {
    std::string error;
    std::vector<std::string> lines;
    const auto data = openrts::tests::test_temp_folder("openrts_server_session_test");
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
    // A dispatcher's console from afar: the script mods' commands refused
    // (the server admin's only, the user 2026-12-18), the refusal journaled.
    {
        auto& game = s->game();
        (void)game.take_log();
        game.connected(901, "127.0.0.1:901");
        // The server in protocol 2: a console's hello, then its packages
        // (out of their legacy envelopes, as the transport hands them).
        game.received_message(901, static_cast<std::uint32_t>(net::v2::MessageType::hello),
                              net::v2::encode(net::v2::Hello{.program = "test", .nick = "DSPmods", .role = net::v2::Role::console}));
        game.received(901, P(Package::snapshot), {});
        net::WireWriter w;
        w.text_u32(u"mod set day_clock night_speed 25");
        game.received(901, P(Package::console_command), w.data());
        std::string all;
        for (const auto& line : game.take_log()) all += line + "\n";
        check(all.find("DSPmods") != std::string::npos && all.find("mod set day_clock night_speed 25") != std::string::npos &&
                  (all.find("dispatcher's console: refused") != std::string::npos || all.find("с пульта диспетчера: отказано") != std::string::npos),
              "a dispatcher's `mod set` refused and journaled: " + all);
        game.closed(901);
    }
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
        // Its first car loaded (testers 2026-12-13: containers gone after a
        // placement saved and loaded again).
        s->game().set_train_cargo(id, {net::Bytes{7, 8, 9}});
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
            const auto cargo_back = s->game().train_cargo(b.id);
            check(!cargo_back.empty() && cargo_back.front() == net::Bytes{7, 8, 9}, "the train back with its cargo");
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

            // Lifted off the track and put again (2026-12-12): kept in the
            // placements' "lifted" folder with its number, notes and cargo;
            // put where it stood, then elsewhere; forgotten.
            const auto kept = s->game().standing_trains().front();
            s->game().set_train_cargo(kept.id, {net::Bytes{1, 2, 3}});
            check(s->game().train_cargo(kept.id).front() == net::Bytes{1, 2, 3}, "a car's cargo set");
            const auto lifted = s->command("lift " + std::to_string(kept.id), quit);
            check(s->game().standing_trains().empty() && !server::is_error_answer(lifted), "lift: off the track (" + lifted + ")");
            const auto lifted_list = s->command("lifted", quit);
            check(lifted_list.find("2401") != std::string::npos, "lifted: listed (" + lifted_list + ")");
            check(s->command("placement list", quit).find("lifted") == std::string::npos, "the lifted are no placement");
            const auto lifted_text = s->command("lifted get", quit);
            std::string lifted_error;
            const auto lifted_read = net::read_placement(std::string_view(lifted_text).substr(lifted_text.rfind("lifted:\n", 0) == 0 ? 8 : 0), lifted_error);
            check(lifted_text.rfind("lifted:\n", 0) == 0 && lifted_error.empty() && lifted_read.size() == 1 && lifted_read.front().lifted_key == 1 &&
                      lifted_read.front().number == 2401 && !lifted_read.front().cars.empty() && lifted_read.front().cars.front().cargo == net::Bytes{1, 2, 3},
                  "lifted get: its key, number and cargo (" + lifted_error + ")");
            const auto put_back = s->command("lifted put 1", quit);
            const auto after_put = s->game().standing_trains();
            check(after_put.size() == 1 && after_put.front().node == kept.node && std::abs(after_put.front().offset - kept.offset) < 0.5 &&
                      after_put.front().number == 2401 && after_put.front().notes == u"до Тимашевской" &&
                      s->game().train_cargo(after_put.front().id).front() == net::Bytes{1, 2, 3},
                  "lifted put: where it stood, its number, notes and cargo (" + put_back + ")");
            check(s->command("lifted", quit).find("2401") == std::string::npos, "put again: no longer lifted");
            if (after_put.size() == 1) {
                (void)s->command("lift " + std::to_string(after_put.front().id), quit);
                const double put_at = kept.offset > 200.0 ? kept.offset - 60.0 : kept.offset + 60.0;
                char put_line[96];
                std::snprintf(put_line, sizeof put_line, "lifted put 1 %u %.3f %d", kept.node, put_at, kept.forward ? 1 : 0);
                const auto put_there = s->command(put_line, quit);
                const auto there = s->game().standing_trains();
                check(there.size() == 1 && there.front().node == kept.node && std::abs(there.front().offset - put_at) < 0.5 && there.front().number == 2401,
                      "lifted put there: elsewhere (" + put_there + ")");
                if (there.size() == 1) (void)s->command("lift " + std::to_string(there.front().id), quit);
                const auto forgot = s->command("lifted forget 1", quit);
                check(s->game().standing_trains().empty() && s->command("lifted get", quit) == "lifted:\n" + net::write_placement(std::vector<net::PlacementTrain>{}),
                      "lifted forget: gone (" + forgot + ")");
                check(server::is_error_answer(s->command("lifted put 1", quit)), "a forgotten train cannot be put");
            }
        }

        // The packet dump from the console: a name in <data>/packet_dumps.
        check(s->command("packets", quit).find("no packet dump") != std::string::npos, "packets: none at first");
        const auto dump_on = s->command("packets on session_test", quit);
        const auto dump_file = data / "packet_dumps" / "session_test.mpdump";
        check(dump_on.find("writing") != std::string::npos && std::filesystem::exists(dump_file), "packets on: " + dump_on);
        check(s->command("packets", quit).find("writing") != std::string::npos, "packets: says it writes");
        check(s->command("packets on ../outside", quit).find("writing") != std::string::npos &&
                  std::filesystem::exists(data / "packet_dumps" / "outside.mpdump") && !std::filesystem::exists(data / "outside.mpdump"),
              "packets on: a name only, kept in the dumps' folder");
        const auto dump_off = s->command("packets off", quit);
        check(dump_off.find("stopped") != std::string::npos, "packets off: " + dump_off);
        check(s->command("packets off", quit).find("no packet dump") != std::string::npos, "packets off twice: none");
        check(s->command("packets sideways", quit).rfind("usage", 0) == 0, "packets: a usage for a wrong word");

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
    p.trains.back().cars.push_back({.flags = 0x301u, .handbrake = 0.5f, .file = u"ChME3\\chme3.eng", .shoes = "composite,composite",
                                     .id = 0x123456789ull});
    const auto again = net::parse_placement(net::write_placement(p), error);
    check(!again.trains.empty() && !again.trains.front().cars.empty() && again.trains.front().cars.front().id == 0x123456789ull,
          "written and read back: the car's lasting number (protocol v2)");
    check(!again.trains.empty() && !net::place_of(again.trains.front()).cars.empty() &&
              net::place_of(again.trains.front()).cars.front().lasting == 0x123456789ull,
          "the console's placing carries it");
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
// A car's data on the server (simulation/car_data.hpp; docs/mods-api.md
// §6.5): set for one car alone by its lasting number, read by its train
// (its own copy), kept with the car in a placement and set again when the
// train is put from it.
void car_data_on_server() {
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    game.tick(0.0);
    check(game.add_train(new_train(car, 1, 90.0, 101), error) == 1u, "data: train 1: " + error);
    const auto numbers = game.car_numbers(1);
    check(numbers.size() == 2, "data: its two cars' lasting numbers");
    if (numbers.size() != 2) return;
    const auto number = [](const double value) {
        core::json5::Value out;
        out.kind = core::json5::Kind::number;
        out.number = value;
        return out;
    };
    const auto read = [&](const std::uint64_t which, const std::string& path) {
        std::string why;
        const auto value = game.car_data(1, which, path, why);
        return value && value->is_number() ? value->number : -1.0;
    };
    const double file_mass = car.mass;
    check(std::abs(read(numbers[0], "mass") - file_mass) < 1e-3 && game.car_data_set(numbers[0]) == "{}", "data: the file's mass, nothing set");
    check(game.set_car_data(1, numbers[0], "mass", number(file_mass + 5000.0), error), "data: the first car heavier: " + error);
    check(std::abs(read(numbers[0], "mass") - (file_mass + 5000.0)) < 1e-3 && std::abs(read(numbers[1], "mass") - file_mass) < 1e-3,
          "data: it alone, its neighbour of the same file keeps the file's");
    const auto definitions = game.car_definitions(1);
    check(definitions.size() == 2 && definitions[0] != &car && definitions[1] == &car && std::abs(car.mass - file_mass) < 1e-6,
          "data: the train reads the car's own copy; the file's definition is not written");
    check(game.take_car_data_changes() == std::vector<std::uint64_t>{numbers[0]} && game.take_car_data_changes().empty(), "data: the change told once");
    // Refusals with their reasons.
    check(!game.set_car_data(1, numbers[0], "shape", number(1.0), error) && !error.empty(), "data: the shape is set only as the car is made");
    check(!game.set_car_data(1, numbers[0], "no_such", number(1.0), error) && !game.set_car_data(1, 999999, "mass", number(1.0), error) &&
              !game.set_car_data(77, numbers[0], "mass", number(1.0), error),
          "data: no such field, no such car, no such train");
    check(game.take_car_data_changes().empty(), "data: a refusal is no change");
    // The train runs on with it.
    for (int k = 1; k <= 20; ++k) game.tick(k * 0.05);
    check(std::abs(read(numbers[0], "mass") - (file_mass + 5000.0)) < 1e-3, "data: kept over the ticks");
    // Kept with the car in a placement, set again when put from it.
    const auto standing = game.standing_trains();
    check(standing.size() == 1 && standing[0].data.size() == 2 && standing[0].data[0].find("mass") != std::string::npos && standing[0].data[1].empty(),
          "data: a standing train carries what is set for its cars");
    if (standing.size() != 1 || standing[0].data.size() != 2) return;
    net::Placement p;
    p.trains.push_back({.number = 7, .node = 1, .offset = 90.0, .forward = true});
    p.trains.back().cars.push_back({.file = u"test\\car.wag", .id = numbers[0], .data = standing[0].data[0]});
    const auto again = net::parse_placement(net::write_placement(p), error);
    check(!again.trains.empty() && !again.trains.front().cars.empty() && again.trains.front().cars.front().data == standing[0].data[0] &&
              net::place_of(again.trains.front()).cars.front().data == standing[0].data[0],
          "data: the placement's data line written, read back and carried by the console's placing");
    check(game.remove_train(1, error), "data: train 1 removed: " + error);
    auto back = new_train(car, 1, 90.0, 102);
    back.records[0].lasting = numbers[0];
    back.data = {standing[0].data[0]};
    const auto id = game.add_train(std::move(back), error);
    check(id.has_value(), "data: put again: " + error);
    if (!id) return;
    const auto now = game.car_numbers(*id);
    std::string why;
    const auto kept = now.size() == 2 ? game.car_data(*id, now[0], "mass", why) : std::nullopt;
    check(now.size() == 2 && now[0] == numbers[0] && kept && std::abs(kept->number - (file_mass + 5000.0)) < 1e-3,
          "data: the car comes back with its number and its mass");
    check(game.reset_car_data(*id, now[0], "", error), "data: reset");
    const auto after = game.car_data(*id, now[0], "mass", why);
    check(after && std::abs(after->number - file_mass) < 1e-3 && game.car_data_set(now[0]) == "{}", "data: the file's again");
    // A car made anew under a number that had data: none of the old.
    check(game.set_car_data(*id, now[1], "mass", number(file_mass + 1000.0), error), "data: the second car's");
    check(game.remove_train(*id, error), "data: removed again");
    auto fresh = new_train(car, 1, 90.0, 103);
    fresh.records[1].lasting = now[1];
    const auto third = game.add_train(std::move(fresh), error);
    const auto last = third ? game.car_numbers(*third) : std::vector<std::uint64_t>{};
    const auto clean = last.size() == 2 ? game.car_data(*third, last[1], "mass", why) : std::nullopt;
    check(clean && std::abs(clean->number - file_mass) < 1e-3, "data: a car put without its data line starts from its file");
    // Who set a value goes with it.
    if (third && last.size() == 2) {
        check(game.set_car_data(*third, last[0], "mass", number(file_mass + 1.0), error, "car_tuning") &&
                  game.car_data_by(last[0]).find("car_tuning") != std::string::npos && game.car_data_by(last[1]) == "{}",
              "data: the mod that set a value is kept beside it: " + game.car_data_by(last[0]));
        // Every value is checked before it is set, the reason told.
        const auto refused = [&](const std::string& path, const double value, const std::string& word) {
            error.clear();
            return !game.set_car_data(*third, last[0], path, number(value), error) && error.find(word) != std::string::npos;
        };
        check(refused("mass", std::numeric_limits<double>::quiet_NaN(), "finite") && refused("mass", std::numeric_limits<double>::infinity(), "finite"),
              "data: not a finite number: " + error);
        check(refused("mass", 0.5, "1 or more expected, 0.5 given") && refused("brakes.max_brake_force", -1.0, "0 or more expected, -1 given"),
              "data: under the field's least: " + error);
        check(refused("couplings.3.break_tension", 1e6, "couplings"), "data: a list's item that is not there: " + error);
        check(game.remove_train(*third, error), "data: the third removed");
    }
    // Before a train is built (trains.Spawning): its draft read and changed,
    // Spawn fields too; the train is built of what stands after it.
    const double file_length = car.length;
    std::string drafted, refusals;
    game.set_spawning([&](server::TrainDraft& draft) {
        std::string why;
        drafted = std::to_string(draft.number) + " " + draft.kind + " " + std::to_string(draft.cars.size()) + " " + draft.cars[0].file;
        const auto length = draft.car_data(0, "length", why);
        check(length && std::abs(length->number - file_length) < 1e-3, "spawning: the draft reads the file's length");
        check(draft.set_car_data(0, "length", number(file_length + 2.0), "long_cars", why), "spawning: a Spawn field set on the draft: " + why);
        check(draft.set_car_data(1, "mass", number(file_mass + 3000.0), "long_cars", why), "spawning: a live field too: " + why);
        why.clear();
        check(!draft.set_car_data(0, "length", number(-1.0), "long_cars", why) && !why.empty(), "spawning: a negative length is refused");
        refusals += why + "\n";
        why.clear();
        check(!draft.set_car_data(0, "no_such", number(1.0), "long_cars", why) && !why.empty(), "spawning: no such field");
        refusals += why + "\n";
    });
    const auto fourth = game.add_train(new_train(car, 1, 90.0, 104), error);
    check(fourth.has_value(), "spawning: the train is built: " + error);
    if (!fourth) return;
    const auto built = game.car_numbers(*fourth);
    const auto built_of = game.car_definitions(*fourth);
    check(drafted.find("104 ") == 0 && drafted.find(" 2 ") != std::string::npos, "spawning: the hook saw the draft: " + drafted);
    check(built.size() == 2 && built_of.size() == 2 && built_of[0] != &car && std::abs(built_of[0]->length - (file_length + 2.0)) < 1e-3 &&
              std::abs(built_of[1]->mass - (file_mass + 3000.0)) < 1e-3 && std::abs(car.length - file_length) < 1e-6,
          "spawning: the train is built with the longer car and the heavier one; the file's own untouched");
    const auto records = game.standing_trains();
    check(records.size() == 1 && records[0].cars.size() == 2 && std::abs(records[0].cars[0].length - (file_length + 2.0)) < 1e-3 &&
              std::abs(records[0].cars[1].mass - (file_mass + 3000.0)) < 1.0,
          "spawning: the cars' records say what the cars are");
    check(built.size() == 2 && game.car_data_by(built[0]).find("long_cars") != std::string::npos && game.car_data_set(built[0]).find("length") != std::string::npos,
          "spawning: what was set and by whom is kept on the car: " + (built.empty() ? std::string() : game.car_data_set(built[0])));
    check(refusals.find("length") != std::string::npos && refusals.find("no_such") != std::string::npos, "spawning: each refusal with its reason: " + refusals);
    // On a car there is the Spawn field stays closed.
    check(built.size() == 2 && !game.set_car_data(*fourth, built[0], "length", number(file_length), error), "spawning: not on a built car");
    // A draft that does not build is built without the mods' changes.
    check(game.remove_train(*fourth, error), "spawning: removed");
    game.set_spawning([&](server::TrainDraft& draft) {
        std::string why;
        check(draft.set_car_data(0, "length", number(1.0e6), "long_cars", why), "spawning: a car a thousand kilometres long passes the field's check: " + why);
    });
    const auto fifth = game.add_train(new_train(car, 1, 90.0, 105), error);
    check(fifth.has_value(), "spawning: a train that does not build as changed is built from its files: " + error);
    if (fifth) {
        const auto plain = game.car_definitions(*fifth);
        const auto its = game.car_numbers(*fifth);
        check(plain.size() == 2 && plain[0] == &car && its.size() == 2 && game.car_data_set(its[0]) == "{}", "spawning: none of the changes is kept");
    }
    game.set_spawning({});
}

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

    // The window's uncoupling menus name the couplings by the cars' files.
    const auto names = game.car_names(1);
    check(names.size() == 4 && std::all_of(names.begin(), names.end(), [](const std::string& n) { return n == "car"; }) && game.car_names(99).empty(),
          "car names: the files' names, no folder or extension");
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
// A cut leaves the cars without the driver's cab nobody's, and a player's
// locomotive takes another's cars in, whoever came up (2026-12-12: the cars
// a player had left stayed his, and an ЧМЭ3 coupling to them was taken
// into his train).
void cut_cars_static() {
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
    const auto hello = net::encode_openrts_hello(net::openrts_features | net::openrts_feature_handover);
    const auto join = [&](const server::ConnectionId c, const std::u16string& nick) {
        game.connected(c, "127.0.0.1:" + std::to_string(c));
        game.received(c, P(Package::login), login(nick));
        take_reply(rec, c);
        game.received(c, P(Package::openrts_hello), hello);
        game.received(c, P(Package::snapshot), {});
        rec.out[c].clear();
    };
    join(1, u"Alice");
    join(2, u"Bob");
    join(3, u"Carol");
    // An engine and two cars.
    const auto with_engine = [&](const std::uint32_t node, const double offset, const std::uint32_t number) {
        auto t = new_train(car, node, offset, number);
        t.records[0].kind = 2;
        t.cars.push_back(t.cars.back());
        auto r = t.records.back();
        r.uid = (number << 18) | 2u;
        t.records.push_back(r);
        return t;
    };
    const auto find = [&](const std::uint32_t id) -> std::optional<server::TrainSummary> {
        for (const auto& t : game.trains())
            if (t.id == id) return t;
        return std::nullopt;
    };

    // Alice's engine and two cars; the cars cut off.
    check(game.add_train(with_engine(1, 50.0, 101), error) == 1u && game.assign(1, "Alice", error), "cut cars: Alice's train: " + error);
    // Grain in its last car: the part keeps it (2026-12-12: it was dropped).
    const auto grain = [&](const std::uint32_t train, const std::uint32_t car) {
        net::OpenrtsCarCargo c{.train = train, .car = car};
        c.loads.push_back({.cargo = 10, .area = 1, .volume = 60.0f, .mass = 60000.0f});
        return net::encode_openrts_car_cargo(c);
    };
    game.received(1, P(Package::car_cargo), grain(1, 2));
    rec.out[1].clear();
    check(game.cut(1, 1, error), "cut cars: cut: " + error);
    std::uint32_t part = 0;
    for (const auto& t : game.trains())
        if (t.id != 1) part = t.id;
    check(part != 0 && find(part) && find(part)->owner == "Alice", "cut cars: the part hers till its place came");
    {
        const auto kept = game.train_cargo(part);
        check(kept.size() == 2 && kept[0].empty() && !kept[1].empty() && game.train_cargo(1).size() == 1 && game.train_cargo(1)[0].empty(),
              "cut cars: the grain went with the part, in its car 2");
    }
    game.tick(now += 0.1);
    const auto cars = find(part);
    check(cars && cars->owner.empty() && cars->kind == 0, "cut cars: the cars without her cab STATIC, nobody's");
    const auto engine = find(1);
    check(engine && engine->owner == "Alice" && engine->kind == 1 && engine->cars == 1, "cut cars: her engine hers still");
    bool told = false;
    for (const auto& g : take(rec, 1))
        if (g.id == P(Package::train_assign))
            if (const auto a = net::decode_train_assign(g.body)) told = told || (a->train == part && !a->assign.mine);
    check(told, "cut cars: Alice told the cars are not hers");

    // Bob's engine, Carol's cars: Carol's openRTS tells the coupling first.
    const auto bob = game.add_train(with_engine(2, 60.0, 102), error);
    const auto carol = game.add_train(new_train(car, 2, 99.0, 103), error);
    check(bob && carol && game.assign(*bob, "Bob", error) && game.assign(*carol, "Carol", error), "cut cars: Bob's and Carol's: " + error);
    game.received(3, P(Package::car_cargo), grain(*carol, 1));
    game.received(3, P(Package::couple), net::encode_couple({.a = *carol, .b = *bob, .end_a = 0, .end_b = 1}));
    {
        // Carol's cars ahead of Bob's engine (its front), as they stood.
        const auto kept = bob ? game.train_cargo(*bob) : std::vector<net::Bytes>{};
        check(kept.size() == 5 && !kept[1].empty() && kept[0].empty() && kept[2].empty(), "cut cars: Carol's grain kept in the train, its car 2");
    }
    const auto merged = find(*bob);
    check(!find(*carol), "cut cars: Carol's cars taken in");
    check(merged && merged->owner == "Bob" && merged->cars == 5, "cut cars: Bob's engine took them, his train still");
}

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

    // The dispatcher's radio zone (2026-12-12): a circle of 5 km round
    // Alice's place, the consoles told; Bob 4 km off hears him and is heard,
    // Carol 16 km off neither; no circles again: everywhere.
    game.received(4, P(Package::openrts_radio_zone),
                  net::encode_radio_zone({.circles = {{.tile_x = 0, .tile_z = 0, .x = 10.0f, .z = 50.0f, .radius = 5000.0f}}}));
    {
        std::optional<std::vector<net::DispatcherZone>> told;
        for (const auto& g : take(rec, 4))
            if (g.id == P(Package::openrts_radio_zones)) told = net::decode_radio_zones(g.body);
        check(told && told->size() == 1 && (*told)[0].nick == u"DSP" && (*told)[0].zone.circles.size() == 1 &&
                  (*told)[0].zone.circles[0].radius == 5000.0f,
              "radio zone: the consoles told every dispatcher's");
    }
    game.received(4, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{1}}));
    check(voices(2).size() == 1 && voices(3).empty(), "radio zone: Bob 4 km off hears the dispatcher, Carol 16 km off not");
    game.received(4, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .last = true}));
    for (const server::ConnectionId c : {1, 2, 3, 4, 5, 6}) take(rec, c);
    game.received(3, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{1}}));
    check(voices(4).empty(), "radio zone: the dispatcher does not hear Carol outside it");
    game.received(3, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .last = true}));
    game.received(2, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{1}}));
    check(voices(4).size() == 1, "radio zone: the dispatcher hears Bob within it");
    game.received(2, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .last = true}));
    game.received(4, P(Package::openrts_radio_zone), net::encode_radio_zone({}));
    for (const server::ConnectionId c : {1, 2, 3, 4, 5, 6}) take(rec, c);
    game.received(4, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{1}}));
    check(voices(3).size() == 1, "radio zone: none again, Carol hears the dispatcher");
    game.received(4, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .last = true}));
    for (const server::ConnectionId c : {1, 2, 3, 4, 5, 6}) take(rec, c);
    // A rectangle (2026-12-21): 3 km along the route's z through Carol's
    // place, 400 m wide; Carol in it hears the dispatcher, Alice and Bob
    // 16 and 12 km off not. The consoles told, with the rectangle (and, for
    // older consoles, circles standing for it).
    game.received(4, P(Package::openrts_radio_zone),
                  net::encode_radio_zone({.rectangles = {{.tile_x = 8, .tile_z = 0, .x = 10.0f, .z = 50.0f, .length = 3000.0f, .width = 400.0f,
                                                          .angle = 90.0f}}}));
    {
        std::optional<std::vector<net::DispatcherZone>> told;
        bool rectangles = false;
        for (const auto& g : take(rec, 4))
            if (g.id == P(Package::openrts_radio_zones)) told = net::decode_radio_zones(g.body, &rectangles);
        check(told && rectangles && told->size() == 1 && (*told)[0].zone.circles.empty() && (*told)[0].zone.rectangles.size() == 1 &&
                  (*told)[0].zone.rectangles[0].angle == 90.0f,
              "radio zone: a rectangle kept and told to the consoles");
    }
    for (const server::ConnectionId c : {1, 2, 3, 5, 6}) take(rec, c);
    game.received(4, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{1}}));
    check(voices(3).size() == 1 && voices(1).empty() && voices(2).empty(), "radio zone: Carol in the rectangle hears the dispatcher, Alice and Bob not");
    game.received(4, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .last = true}));
    for (const server::ConnectionId c : {1, 2, 3, 4, 5, 6}) take(rec, c);
    game.received(2, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{1}}));
    check(voices(4).empty(), "radio zone: the dispatcher does not hear Bob outside the rectangle");
    game.received(2, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .last = true}));
    for (const server::ConnectionId c : {1, 2, 3, 4, 5, 6}) take(rec, c);
    // An older console's zone (its circles alone, nothing after them):
    // taken as before.
    {
        auto older = net::encode_radio_zone({.circles = {{.tile_x = 2, .tile_z = 0, .x = 10.0f, .z = 50.0f, .radius = 1000.0f}}});
        older.resize(1 + 16);
        game.received(4, P(Package::openrts_radio_zone), older);
        std::optional<std::vector<net::DispatcherZone>> told;
        for (const auto& g : take(rec, 4))
            if (g.id == P(Package::openrts_radio_zones)) told = net::decode_radio_zones(g.body);
        check(told && told->size() == 1 && (*told)[0].zone.circles.size() == 1 && (*told)[0].zone.rectangles.empty(),
              "radio zone: an older console's circles taken as before");
        for (const server::ConnectionId c : {1, 2, 3, 5, 6}) take(rec, c);
        game.received(4, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{1}}));
        check(voices(2).size() == 1 && voices(3).empty(), "radio zone: an older console's circle round Bob: Bob hears, Carol not");
        game.received(4, P(Package::openrts_voice), net::encode_voice({.sequence = 1, .last = true}));
    }
    game.received(4, P(Package::openrts_radio_zone), net::encode_radio_zone({}));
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

// The selector's voice (net::VoiceFrame::selector, 2026-12-18): a console's
// frame goes to the consoles the selector's model names and to nobody else:
// not by the radio, not to a player; the last words of a talk go to those
// who heard it, for half a second after the button; without a model, or
// from a player, nowhere.
void selector_voice() {
    auto network = switch_track();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    options.consoles = true;
    server::GameServer game(rec, options, *network, nullptr);
    double now = 0.0;
    game.tick(now);
    // A player beside the route's start: the radio would reach him.
    game.connected(1, "127.0.0.1:1");
    game.received(1, P(Package::login), login(u"Alice"));
    take_reply(rec, 1);
    game.received(1, P(Package::openrts_hello), net::encode_openrts_hello(net::openrts_player_features));
    game.received(1, P(Package::snapshot), {});
    net::PlayerPosition place;
    place.x = 10.0f;
    place.z = 50.0f;
    game.received(1, P(Package::player_pos), net::encode_player_pos(place));
    // Three dispatchers' consoles: the users 2, 3 and 4.
    for (const server::ConnectionId c : {2, 3, 4}) {
        game.connected(c, "127.0.0.1:" + std::to_string(c));
        game.received(c, P(Package::console_login), login(c == 2 ? u"Ivanov" : c == 3 ? u"Petrova" : u"Sidorov"));
        take_reply(rec, c);
    }
    const auto voices = [&](const server::ConnectionId c) {
        std::vector<net::VoiceFrame> out;
        for (const auto& g : take(rec, c))
            if (g.id == P(Package::openrts_voice))
                if (auto f = net::decode_voice(g.body)) out.push_back(*f);
        return out;
    };
    const auto clear = [&] {
        for (const server::ConnectionId c : {1, 2, 3, 4}) take(rec, c);
    };
    const auto says = [&](const server::ConnectionId c, const std::uint16_t sequence, const bool last = false) {
        net::VoiceFrame f;
        f.sequence = sequence;
        f.last = last;
        f.selector = true;
        if (!last) f.opus = net::Bytes{7, 8, 9};
        game.received(c, P(Package::openrts_voice), net::encode_voice(f));
    };
    clear();
    // No signalling line on the server: a selector's frame goes nowhere (the radio does not take it).
    says(2, 0);
    check(voices(1).empty() && voices(3).empty() && voices(4).empty(), "selector: without the consoles' line a frame goes nowhere, not to the radio either");
    // The model: who hears whom now.
    std::map<std::uint32_t, std::vector<std::uint32_t>> hears;
    game.set_selector_hears([&](const std::uint32_t user) {
        const auto it = hears.find(user);
        return it == hears.end() ? std::vector<std::uint32_t>{} : it->second;
    });
    hears[2] = {3};
    says(2, 0);
    const auto petrova = voices(3);
    check(petrova.size() == 1 && petrova[0].selector && petrova[0].dispatcher && petrova[0].speaker == 2 && petrova[0].nick == u"Ivanov" &&
              petrova[0].opus == net::Bytes({7, 8, 9}) && petrova[0].gain > 0.99f && petrova[0].distance == net::voice_no_distance && !petrova[0].place,
          "selector: the one in the talk hears it, as it was said, marked as the selector's");
    check(voices(4).empty() && voices(1).empty() && voices(2).empty(), "selector: not the third console, not a player, not the speaker himself");
    // A channel: two listeners.
    hears[2] = {3, 4, 2, 99};
    says(2, 1);
    check(voices(3).size() == 1 && voices(4).size() == 1 && voices(2).empty(), "selector: everybody in the channel hears it; himself and a user gone do not count");
    // The button is up: the talk's last words and its end still reach those who heard it.
    hears[2] = {};
    says(2, 2);
    says(2, 3, true);
    const auto tail = voices(3);
    check(tail.size() == 2 && !tail[0].last && tail[1].last && voices(4).size() == 2, "selector: the last words and the talk's end reach its listeners after the button");
    says(2, 0);
    check(voices(3).empty() && voices(4).empty(), "selector: a talk ended: with no button held the next frame goes nowhere");
    // Words half a second after the model named nobody are nobody's.
    hears[2] = {3};
    says(2, 0);
    hears[2] = {};
    game.tick(now += 1.0);
    clear();
    says(2, 1);
    check(voices(3).empty(), "selector: a second after the button nothing more is relayed");
    // A player cannot speak on the selector; a console's radio talk is not the selector's.
    hears[1] = {3};
    says(1, 0);
    check(voices(3).empty() && voices(2).empty(), "selector: a player's frame with the selector's mark goes nowhere");
    game.received(2, P(Package::openrts_voice), net::encode_voice({.sequence = 0, .opus = net::Bytes{1}}));
    const auto radio = voices(1);
    check(radio.size() == 1 && !radio[0].selector && radio[0].dispatcher, "selector: a console's radio talk goes by the radio as before");
    game.set_selector_hears({});
}

// The radio call (protocol v2's radio_call, 2026-12-13): to those who would
// hear the caller on the radio, each told how, filled in by the server
// whatever the client wrote; back to the caller with how many it reached;
// one in net::v2::radio_call_interval s; the dispatcher within his radio
// zone; to one nick alone; another channel dropped.
void radio_call() {
    namespace v2 = net::v2;
    using v2::MessageType;
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    options.counts = {20, 0, 1, 2};
    options.protocol = 2;
    options.consoles = true;
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    double now = 0.0;
    game.tick(now);
    const auto type = [](const MessageType m) { return static_cast<std::uint32_t>(m); };
    const auto features = net::encode_openrts_hello(net::openrts_player_features);
    // A protocol 2 player at tile_x (2048 m each) of the route, in `train`.
    const auto join = [&](const server::ConnectionId c, const std::string& nick, const std::int16_t tile_x, const std::uint32_t train) {
        game.connected(c, "127.0.0.1:" + std::to_string(c));
        game.received_message(c, type(MessageType::hello), v2::encode(v2::Hello{.program = "test", .nick = nick}));
        game.received(c, P(Package::openrts_hello), features);
        game.received(c, P(Package::snapshot), {});
        net::PlayerPosition p;
        p.train = train;
        p.tile_x = tile_x;
        p.x = 10.0f;
        p.z = 50.0f;
        game.received(c, P(Package::player_pos), net::encode_player_pos(p));
    };
    // The calls a connection got since the last look; its messages taken.
    const auto calls = [&](const server::ConnectionId c) {
        std::vector<v2::RadioCall> got;
        for (const auto& m : rec.messages[c])
            if (m.type == type(MessageType::radio_call))
                if (auto call = v2::decode_radio_call(m.body)) got.push_back(*call);
        rec.messages[c].clear();
        return got;
    };
    const auto call = [&](const server::ConnectionId c, const v2::RadioCall& m) {
        game.received_message(c, type(MessageType::radio_call), v2::encode(m));
    };

    auto made = new_train(car, 1, 45.0, 2104);
    made.name = u"Ласточка";
    const auto a = game.add_train(made, error);
    check(a.has_value(), "radio call: train placed: " + error);
    join(1, "Alice", 0, a ? *a : 0);
    join(2, "Bob", 2, 0);   // 4096 m from Alice
    join(3, "Carol", 8, 0); // 16 km from Alice
    game.connected(4, "127.0.0.1:4");
    game.received_message(4, type(MessageType::hello), v2::encode(v2::Hello{.program = "test", .nick = "DSP", .role = v2::Role::console}));
    for (const server::ConnectionId c : {1, 2, 3, 4}) calls(c);

    // Alice calls (what her client wrote in it is not taken): Bob 4 km off
    // hears it as her voice, with her train's number and name; Carol 16 km
    // off not; the dispatcher at 70 %; she is told 2 heard it.
    call(1, {.caller = 99, .nick = "Mallory", .dispatcher = true, .number = 1});
    {
        const auto bob = calls(2);
        check(bob.size() == 1 && bob[0].caller != 99 && bob[0].nick == "Alice" && !bob[0].dispatcher && a && bob[0].train == *a &&
                  bob[0].number == 2104 && bob[0].train_name == "Ласточка" && bob[0].distance == 4096 && std::abs(bob[0].gain - 0.672f) < 0.01f &&
                  std::abs(bob[0].signal - 0.59f) < 0.01f && !bob[0].echo,
              "radio call: Bob 4 km off gets Alice's, her train 2104 \"Ласточка\", 4096 m, at about 67%");
        check(calls(3).empty(), "radio call: not beyond 10 km");
        const auto dsp = calls(4);
        check(dsp.size() == 1 && std::abs(dsp[0].gain - 0.7f) < 0.01f && dsp[0].distance == net::voice_no_distance && dsp[0].nick == "Alice",
              "radio call: the dispatcher at 70%, no distance");
        const auto echo = calls(1);
        check(echo.size() == 1 && echo[0].echo && echo[0].heard == 2 && echo[0].nick == "Alice", "radio call: back to Alice, 2 heard it");
    }
    // Again at once: dropped, no answer either.
    call(1, {});
    check(calls(1).empty() && calls(2).empty() && calls(4).empty(), "radio call: one in 4 s, the next dropped");

    // The dispatcher calls (his own interval): everyone, 16 km off too.
    call(4, {});
    {
        const auto carol = calls(3);
        check(carol.size() == 1 && carol[0].dispatcher && carol[0].nick == "DSP" && carol[0].train == 0 && std::abs(carol[0].gain - 0.7f) < 0.01f,
              "radio call: the dispatcher's heard 16 km off at 70%");
        const auto echo = calls(4);
        check(calls(1).size() == 1 && calls(2).size() == 1 && echo.size() == 1 && echo[0].echo && echo[0].heard == 3,
              "radio call: the dispatcher's by all three, told so");
    }

    // His radio zone, a circle of 5 km round Alice: Alice and Bob get his
    // call, Carol not; Carol's reaches nobody (Bob 12 km off, outside the
    // zone), told so.
    game.received(4, P(Package::openrts_radio_zone),
                  net::encode_radio_zone({.circles = {{.tile_x = 0, .tile_z = 0, .x = 10.0f, .z = 50.0f, .radius = 5000.0f}}}));
    game.tick(now += 4.5);
    call(4, {});
    check(calls(1).size() == 1 && calls(2).size() == 1 && calls(3).empty(), "radio call: the dispatcher's within his zone alone");
    check(calls(4).size() == 1, "radio call: and back to him");
    call(3, {});
    {
        const auto echo = calls(3);
        check(calls(4).empty() && calls(2).empty() && echo.size() == 1 && echo[0].echo && echo[0].heard == 0,
              "radio call: Carol outside the zone and 12 km from Bob: nobody, told so");
    }

    // To one nick: the dispatcher alone; another channel: nothing, its
    // interval not taken.
    game.tick(now += 4.5);
    call(1, {.channel = static_cast<v2::RadioChannel>(5)});
    check(calls(1).empty() && calls(2).empty() && calls(4).empty(), "radio call: another channel dropped");
    call(1, {.to = "DSP"});
    {
        const auto dsp = calls(4);
        const auto echo = calls(1);
        check(dsp.size() == 1 && dsp[0].to == "DSP" && calls(2).empty() && echo.size() == 1 && echo[0].heard == 1,
              "radio call: to the dispatcher alone");
    }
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

// The industry's statistics through the server (docs/server.md, "Industry
// statistics"): Alice's openRTS loads a car of the train (0x461C), Bob
// drives it, the server counts his run from his positions; Bob unloads.
void industry() {
    auto network = simulation::straight_test_track(2000.0);
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    double now = 0.0;
    game.tick(now);
    check(game.add_train(new_train(car, 1, 500.0, 101), error) == 1u, "industry: a train: " + error);
    const std::pair<server::ConnectionId, std::u16string> players[] = {{1, u"Alice"}, {2, u"Bob"}};
    for (const auto& [c, nick] : players) {
        game.connected(c, "127.0.0.1:" + std::to_string(c));
        game.received(c, P(Package::login), login(nick));
        take_reply(rec, c);
        game.received(c, P(Package::openrts_hello), net::encode_openrts_hello());
        game.received(c, P(Package::snapshot), {});
        rec.out[c].clear();
    }
    const auto& stats = game.industry();
    const auto record = [&](const std::string& nick) {
        const auto found = stats.players().find(nick);
        return found == stats.players().end() ? server::IndustryRecord{} : found->second;
    };
    const auto* coal = formats::CargoKinds().find(std::string_view("coal"));
    check(coal != nullptr, "industry: RTS's coal");
    if (!coal) return;

    // Alice pours 60 t of coal into the first car, in two messages, while
    // the cars are nobody's (anyone loads those).
    net::OpenrtsCarCargo cargo{.train = 1, .car = 0};
    cargo.loads.push_back({.cargo = coal->code, .area = 1, .volume = 20.0f, .mass = 20000.0f});
    game.received(1, P(Package::car_cargo), net::encode_openrts_car_cargo(cargo));
    cargo.loads[0].mass = 60000.0f;
    game.received(1, P(Package::car_cargo), net::encode_openrts_car_cargo(cargo));
    auto alice = record("Alice");
    check(std::abs(alice.loaded_kg - 60000.0) < 1.0 && alice.cars_loaded == 1 && alice.cargo.contains("coal"),
          "industry: Alice loaded 60 t of coal into one car");
    check(game.assign(1, "Bob", error), "industry: Bob drives it: " + error);
    // Bob's now: Alice's cargo for it refused (step 3, its crew loads it).
    {
        net::OpenrtsCarCargo more{.train = 1, .car = 1};
        more.loads.push_back({.cargo = coal->code, .area = 1, .volume = 20.0f, .mass = 20000.0f});
        game.received(1, P(Package::car_cargo), net::encode_openrts_car_cargo(more));
        check(record("Alice").cars_loaded == 1 && game.train_cargo(1).size() == 2 && game.train_cargo(1)[1].empty(),
              "industry: Alice's cargo into Bob's train refused");
    }

    // Bob's positions at 10 m/s for 30 s: 300 m with 60 t.
    simulation::Train ghost({{.definition = &car}, {.definition = &car}});
    std::string why;
    check(ghost.place(*network, 1, 500.0, true, &why), "industry: a place: " + why);
    auto pos = net::position_of(ghost);
    check(pos.has_value(), "industry: a position");
    if (!pos) return;
    pos->speed = 10.0f;
    for (int step = 0; step < 60; ++step) {
        if (step % 2 == 0) game.received(2, P(Package::train_pos), net::encode_train_pos(1, *pos));
        game.tick(now += 0.5);
    }
    auto bob = record("Bob");
    check(bob.cars_moved == 1 && std::abs(bob.tonne_km - 18.0) < 0.5 && std::abs(bob.car_km - 0.3) < 0.01,
          "industry: Bob moved one loaded car 300 m, 18 tonne-km (" + std::to_string(bob.tonne_km) + ")");
    check(record("Alice").tonne_km == 0.0, "industry: Alice did not run it");

    // His train stands: no more run, even with time passing.
    game.received(2, P(Package::train_stands), net::encode_train_id(1));
    for (int step = 0; step < 10; ++step) game.tick(now += 0.5);
    check(std::abs(record("Bob").tonne_km - bob.tonne_km) < 1e-9, "industry: a standing train runs nothing");

    // Bob's openRTS empties it.
    cargo.loads.clear();
    game.received(2, P(Package::car_cargo), net::encode_openrts_car_cargo(cargo));
    bob = record("Bob");
    check(std::abs(bob.unloaded_kg - 60000.0) < 1.0 && bob.cars_unloaded == 1, "industry: Bob unloaded 60 t");
    const auto text = server::industry_text(game);
    check(text.find("Alice: loaded 60.0 t (1 cars)") != std::string::npos && text.find("Bob:") != std::string::npos,
          "industry: the command's table: " + text);
}

// TRAFFIC trains the server drives (docs/server.md, "Traffic"): one body the
// way the junctions lie; it stands till told to go (RTS's console's 0x4505
// too), stops 10 m short of the track's end and of a train standing ahead,
// sends its place every 0.5 s while it moves, turns, stops when told on the
// move, takes the console's speed (0x4508), couples when allowed, and is
// left standing once another kind.
// A train the server steps itself (here TRAFFIC) moves by its own physics
// alone: the players' trains' extrapolation between their places (5 s at
// their last speed) leaves it. Until 2026-12-14 both moved it, some twice
// as far as its speed took it.
void own_trains_move_once() {
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    double now = 0.0;
    game.tick(now);
    check(game.add_train(new_train(car, 1, 45.0, 101), error) == 1u && game.set_kind(1, 2, error) && game.traffic_go(1, true, error),
          "move once: a TRAFFIC train going: " + error);
    const auto place = [&] {
        unsigned node = 0;
        double offset = 0.0;
        float speed = 0.0f;
        for (const auto& t : game.trains()) {
            if (t.id != 1) continue;
            (void)std::sscanf(t.where.c_str(), "node %u at %lf m", &node, &offset);
            speed = t.speed;
        }
        return std::tuple{node, offset, speed};
    };
    for (int i = 0; i < 60; ++i) game.tick(now += 0.05);
    const auto [node0, from, speed0] = place();
    double by_speed = 0.0;
    for (int i = 0; i < 20; ++i) {
        game.tick(now += 0.05);
        by_speed += std::abs(static_cast<double>(std::get<2>(place()))) * 0.05;
    }
    const auto [node1, to, speed1] = place();
    const double moved = std::abs(to - from);
    check(node0 == 1 && node1 == 1 && by_speed > 0.3, "move once: moving along node 1 (" + std::to_string(by_speed) + " m by its speed)");
    check(std::abs(moved - by_speed) < 0.25 * by_speed + 0.05,
          "move once: it moved as far as its speed took it: " + std::to_string(moved) + " m, by its speed " + std::to_string(by_speed) + " m");
}

// Nobody's cars on the server (step 3, 2026-12-14; until then walls here,
// moved by nobody): a TRAFFIC train runs into a standing train nobody runs
// and moves it, its places going to the players; a player's push moves
// one; a derailment in a train the server steps is told, and none happens
// with derailment off (ServerOptions::derailment, --no-derail; 2026-12-20).
// (A coupler break is not made here: the test cars' joints stay closed
// under a push.)
void nobodys_cars_on_the_server() {
    const auto network = switch_track();
    // `strong`: couplers and buffers that hold, locks that do not catch at
    // these speeds (they meet as buffers: the cars pushed on, not coupled
    // to the TRAFFIC train); else the test car's zeros (any force breaks a
    // coupler, any hit derails).
    const auto make_car = [](const bool strong) {
        auto car = car_definition();
        if (strong) {
            car.derail_buffer_force = 1.0e8f;
            for (auto& c : car.couplings) {
                c.break_tension = c.break_compression = 1.0e9f;
                c.velocity = 50.0f;
            }
        }
        return car;
    };
    const auto strong = make_car(true);
    const auto weak = make_car(false);
    struct World {
        Recorder rec;
        std::unique_ptr<server::GameServer> game;
        double now = 0.0;
        std::string error;
        bool derailment = true; // ServerOptions::derailment
    };
    const auto world = [&](World& w) {
        server::ServerOptions options;
        options.route_id = "testroute";
        options.derailment = w.derailment;
        w.game = std::make_unique<server::GameServer>(w.rec, options, *network, nullptr);
        w.game->tick(w.now);
        w.game->connected(1, "127.0.0.1:1");
        w.game->received(1, P(Package::login), login(u"Alice"));
        take_reply(w.rec, 1);
        w.game->received(1, P(Package::openrts_hello), net::encode_openrts_hello());
    };
    const auto rear_of = [](server::GameServer& game, const std::uint32_t id) {
        double offset = -1.0;
        for (const auto& t : game.trains()) {
            unsigned node = 0;
            if (t.id == id) (void)std::sscanf(t.where.c_str(), "node %u at %lf m", &node, &offset);
        }
        return offset;
    };
    const auto about = [](const std::vector<Got>& got, const std::uint16_t package, const std::uint32_t train) {
        std::size_t n = 0;
        for (const auto& g : got) {
            if (g.id != package) continue;
            net::WireReader r(g.body);
            if (r.u32() == train) ++n;
        }
        return n;
    };
    // A TRAFFIC train going; nobody's two cars put 0.8 m ahead of it once
    // it has its speed (too near to stop short).
    const auto traffic_into = [&](World& w, const formats::WagonDefinition& car) -> std::uint32_t {
        check(w.game->add_train(new_train(car, 1, 45.0, 101), w.error) == 1u && w.game->set_kind(1, 2, w.error) &&
                  w.game->traffic_go(1, true, w.error),
              "nobody's: a TRAFFIC train going: " + w.error);
        for (int i = 0; i < 160; ++i) w.game->tick(w.now += 0.05);
        const double front = rear_of(*w.game, 1) + 32.0;
        const auto loose = w.game->add_train(new_train(car, 1, front + 0.8 + 32.0, 102), w.error);
        check(loose.has_value(), "nobody's: two cars nobody runs just ahead: " + w.error);
        w.game->received(1, P(Package::snapshot), {});
        w.rec.out[1].clear();
        return loose.value_or(0);
    };
    {
        World w;
        world(w);
        const auto loose = traffic_into(w, strong);
        const double before = rear_of(*w.game, loose);
        std::vector<Got> got;
        for (int i = 0; i < 60; ++i) {
            w.game->tick(w.now += 0.05);
            for (auto& g : take(w.rec, 1)) got.push_back(std::move(g));
        }
        const double after = rear_of(*w.game, loose);
        check(after > before + 0.05, "nobody's: the TRAFFIC train moved the cars nobody runs (" + std::to_string(before) + " -> " +
                                         std::to_string(after) + " m)");
        check(about(got, P(Package::openrts_train_motion), loose) + about(got, P(Package::train_pos), loose) > 0,
              "nobody's: their places go to the players");
        check(rear_of(*w.game, 1) + 32.0 < after + 0.1, "nobody's: the TRAFFIC train held at them, not through them");
    }
    {
        // Alice's train with nobody's ahead: her openRTS's push moves them.
        World w;
        world(w);
        const auto alice = w.game->add_train(new_train(strong, 1, 45.0, 101), w.error);
        const auto loose = w.game->add_train(new_train(strong, 1, 45.0 + 0.8 + 32.0, 102), w.error);
        check(alice && loose && w.game->assign(*alice, "Alice", w.error), "nobody's: Alice's train behind two cars nobody runs: " + w.error);
        w.game->received(1, P(Package::snapshot), {});
        const double before = rear_of(*w.game, loose.value_or(0));
        for (int i = 0; i < 40; ++i) {
            net::WireWriter push;
            push.u32(loose.value_or(0));
            push.u32((102u << 18) | 1u); // its rear car
            push.f32(2.0e5f);
            w.game->received(1, P(Package::openrts_push), push.data());
            w.game->tick(w.now += 0.05);
        }
        const double after = rear_of(*w.game, loose.value_or(0));
        check(after > before + 0.05, "nobody's: Alice's push moved them (" + std::to_string(before) + " -> " + std::to_string(after) + " m)");
        // Nor do her packages move or derail them: the server does.
        net::Derail d;
        d.train = loose.value_or(0);
        d.derailed = {1, 0};
        w.rec.out[1].clear();
        w.game->received(1, P(Package::derail), net::encode_derail(d));
        check(about(take(w.rec, 1), P(Package::derail), loose.value_or(0)) == 0, "nobody's: Alice's derail of them refused");
    }
    {
        // A hit that derails (the test car's zero DerailBufferForce): told.
        World w;
        world(w);
        const auto loose = traffic_into(w, weak);
        std::vector<Got> got;
        for (int i = 0; i < 60; ++i) {
            w.game->tick(w.now += 0.05);
            for (auto& g : take(w.rec, 1)) got.push_back(std::move(g));
        }
        check(about(got, P(Package::derail), 1) + about(got, P(Package::derail), loose) > 0,
              "nobody's: a derailment in a train the server steps told to the players");
        // The journal says why, at what speed, what is under it and who is
        // near (testers 2026-12-21: a derailment with no cause in sight).
        std::string line;
        for (const auto& l : w.game->take_log())
            if (l.find("derailed: cars") != std::string::npos) line = l;
        check(line.find("a blow at its end") != std::string::npos && line.find("km/h") != std::string::npos &&
                  line.find("trains near: ") != std::string::npos,
              "nobody's: the derailment's journal line says the blow, the speed and the trains near: " + line);
    }
    {
        // A junction under a train nobody drives is not thrown, whatever the
        // track's occupancy says (testers 2026-12-21: the dispatcher could).
        World w;
        world(w);
        const auto standing = w.game->add_train(new_train(strong, 2, 20.0, 103), w.error);
        check(standing.has_value(), "under a train: two cars nobody drives over junction 20: " + w.error);
        w.game->tick(w.now += 0.05);
        auto* state = network->junction(20);
        state->occupied = false;
        state->occupants.clear(); // as if the occupancy had lost it
        const auto before = state->selected;
        check(!w.game->set_junction(20, 1 - before, std::nullopt, w.error) && network->junction(20)->selected == before &&
                  w.error.find("under train") != std::string::npos,
              "under a train: the dispatcher's throw refused: " + w.error);
        net::WireWriter hand;
        hand.u32(19);
        hand.u32(1 - before);
        w.game->received(1, P(Package::junction_request), hand.data());
        check(network->junction(20)->selected == before, "under a train: a player's hand throw refused too");
        check(w.game->remove_train(standing.value_or(0), w.error), "under a train: the train taken off: " + w.error);
        w.game->tick(w.now += 0.05);
        check(w.game->set_junction(20, 1 - before, std::nullopt, w.error) && network->junction(20)->selected == 1 - before,
              "under a train: with it gone the junction is thrown: " + w.error);
    }
    {
        // The same hit with derailment off (--no-derail): nothing comes off,
        // nothing told; set_derailment (the console's `derail on`) turns it on again.
        World w;
        w.derailment = false;
        world(w);
        check(!w.game->derailment(), "no derailment: the server's option");
        const auto loose = traffic_into(w, weak);
        std::vector<Got> got;
        for (int i = 0; i < 60; ++i) {
            w.game->tick(w.now += 0.05);
            for (auto& g : take(w.rec, 1)) got.push_back(std::move(g));
        }
        check(about(got, P(Package::derail), 1) + about(got, P(Package::derail), loose) == 0,
              "no derailment: the TRAFFIC train's hit derails nothing, nothing told");
        w.game->set_derailment(true);
        check(w.game->derailment(), "no derailment: turned on again");
    }
}

// Per-car packages stamped with the structure version their cars were
// written for (step 3): one for the train's cars as they are taken, one
// for its cars before a cut dropped (counted, the cargo not kept), the
// unpublished cut too (a fresh hash of its cars); unstamped as before.
void stamped_packages() {
    namespace v2 = net::v2;
    using v2::MessageType;
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    options.protocol = 2;
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    double now = 0.0;
    game.tick(now);
    const auto type = [](const MessageType m) { return static_cast<std::uint32_t>(m); };
    game.connected(1, "127.0.0.1:1");
    game.received_message(1, type(MessageType::hello), v2::encode(v2::Hello{.oldest = 1, .newest = v2::revision, .program = "test", .nick = "Ann"}));
    auto made = new_train(car, 1, 80.0, 101);
    made.cars.push_back(made.cars.back());
    made.records.push_back(made.records.back());
    made.records.back().uid = (101u << 18) | 2u;
    const auto a = game.add_train(made, error);
    check(a && game.assign(*a, "Ann", error), "stamps: Ann's train of 3 cars: " + error);
    if (!a) return;
    game.received(1, P(Package::snapshot), {});
    game.tick(now += 0.1);
    const auto version = [&]() -> std::uint64_t {
        rec.messages[1].clear();
        game.received_message(1, type(MessageType::structure_ask), v2::encode(v2::StructureAsk{.trains = {static_cast<v2::TrainId>(*a)}}));
        for (const auto& m : rec.messages[1])
            if (m.type == type(MessageType::train_structure))
                if (const auto s = v2::decode_train_structure(m.body)) return s->version;
        return 0;
    };
    const auto stale = [&] {
        for (const auto& u : game.users())
            if (u.nick == "Ann") return u.stale;
        return 0xFFFFFFFFu;
    };
    const auto kept = [&](const std::uint32_t c) {
        for (const auto& t : game.standing_trains())
            if (t.id == *a) return c < t.cargo.size() && !t.cargo[c].empty();
        return false;
    };
    const auto cargo = [&](const std::uint32_t c, const std::uint64_t v) {
        net::OpenrtsCarCargo body{.train = *a, .car = c};
        body.loads.push_back({.cargo = 1, .mass = 1000.0f});
        game.received(1, P(Package::car_cargo), net::encode_openrts_car_cargo(body), {.train = *a, .version = v});
    };
    const auto v1 = version();
    check(v1 != 0, "stamps: the train has a version");
    cargo(0, v1);
    check(stale() == 0 && kept(0), "stamps: one for its cars as they are taken");
    check(game.cut(*a, 2, error), "stamps: the console cuts it before car 3: " + error);
    game.tick(now += 0.1);
    const auto v_cut = version();
    check(v_cut > v1, "stamps: the cut gives the train a new version");
    cargo(1, v1);
    check(stale() == 1 && !kept(1), "stamps: one for its cars before the cut dropped (" + std::to_string(stale()) + ")");
    cargo(1, v_cut);
    check(stale() == 1 && kept(1), "stamps: one for its cars since taken");
    cargo(0, 0);
    check(stale() == 1, "stamps: an unstamped one taken as before");
    // A cut not yet published: the version the same, its cars not.
    check(game.cut(*a, 1, error), "stamps: cut again, before car 2: " + error);
    cargo(0, v_cut);
    check(stale() == 2, "stamps: one for its cars before an unpublished cut dropped (" + std::to_string(stale()) + ")");
}

// A train the server steps (TRAFFIC) up against a player's train: held at
// it on the server, its pushes to the player's openRTS (openrts_push at
// that train's rear car). Until 2026-12-14 it ran through on the server.
void server_trains_meet_players() {
    auto network = switch_track();
    auto car = car_definition();
    car.derail_buffer_force = 1.0e6f; // a touch is no collision
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    double now = 0.0;
    game.tick(now);
    game.connected(1, "127.0.0.1:1");
    game.received(1, P(Package::login), login(u"Alice"));
    take_reply(rec, 1);
    game.received(1, P(Package::openrts_hello), net::encode_openrts_hello());
    check(game.add_train(new_train(car, 1, 45.0, 101), error) == 1u && game.set_kind(1, 2, error) && game.traffic_go(1, true, error),
          "meet: a TRAFFIC train going: " + error);
    const auto rear_of = [&](const std::uint32_t id) {
        double offset = -1.0;
        for (const auto& t : game.trains()) {
            unsigned node = 0;
            if (t.id == id) (void)std::sscanf(t.where.c_str(), "node %u at %lf m", &node, &offset);
        }
        return offset;
    };
    for (int i = 0; i < 160; ++i) game.tick(now += 0.05);
    // Its front 32 m ahead of its rear; Alice's train 0.8 m ahead of that,
    // too near for its driver to stop short of it at its speed.
    const double front = rear_of(1) + 32.0;
    const auto alice = game.add_train(new_train(car, 1, front + 0.8 + 32.0, 102), error);
    check(alice && game.assign(*alice, "Alice", error), "meet: Alice's train just ahead: " + error);
    const std::uint32_t id = alice ? *alice : 0;
    game.received(1, P(Package::snapshot), {});
    rec.out[1].clear();
    std::size_t pushes = 0;
    bool at_rear = true;
    for (int i = 0; i < 60; ++i) {
        game.tick(now += 0.05);
        for (const auto& g : take(rec, 1)) {
            if (g.id != P(Package::openrts_push)) continue;
            net::WireReader r(g.body);
            const auto train = r.u32();
            const auto uid = r.u32();
            const float force = r.f32();
            if (train != id || force <= 0.0f) continue;
            ++pushes;
            at_rear = at_rear && uid == ((102u << 18) | 1u);
        }
    }
    check(pushes > 0 && at_rear, "meet: Alice's openRTS gets the pushes at her train's rear car (" + std::to_string(pushes) + ")");
    check(rear_of(1) + 32.0 < rear_of(id) + 0.1, "meet: the TRAFFIC train held at Alice's, not through it (" + std::to_string(rear_of(1) + 32.0) +
                                                    " m, hers from " + std::to_string(rear_of(id)) + " m)");
}

void traffic() {
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.consoles = true;
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    double now = 0.0;
    game.tick(now);
    const auto run = [&](const double seconds) {
        for (double t = 0.0; t < seconds; t += 0.05) game.tick(now += 0.05);
    };
    // Its rear end (the RTS position's) and speed.
    struct Place {
        unsigned node = 0;
        double offset = 0.0;
        float speed = 0.0f;
        [[nodiscard]] std::string text() const {
            return "node " + std::to_string(node) + " at " + std::to_string(offset) + " m, " + std::to_string(speed) + " m/s";
        }
    };
    const auto place = [&](const std::uint32_t id) {
        Place p;
        for (const auto& t : game.trains()) {
            if (t.id != id) continue;
            (void)std::sscanf(t.where.c_str(), "node %u at %lf m", &p.node, &p.offset);
            p.speed = t.speed;
        }
        return p;
    };
    // A player watching (an openRTS one: in the world without a train), and
    // the dispatcher's console.
    game.connected(1, "127.0.0.1:1");
    game.received(1, P(Package::login), login(u"Alice"));
    take_reply(rec, 1);
    game.received(1, P(Package::openrts_hello), net::encode_openrts_hello());
    game.received(1, P(Package::snapshot), {});
    game.connected(2, "127.0.0.1:2");
    game.received(2, P(Package::console_login), login(u"DSP"));
    take_reply(rec, 2);
    game.received(2, P(Package::snapshot), {});
    const auto flag = [&](const std::uint16_t id, const std::uint32_t train, const std::uint8_t value) {
        net::WireWriter w;
        w.u32(train);
        w.u8(value);
        game.received(2, id, w.data());
    };

    check(game.add_train(new_train(car, 1, 45.0, 101), error) == 1u, "traffic: train 1: " + error);
    check(!game.traffic_go(1, true, error) && error.find("not TRAFFIC") != std::string::npos, "traffic: a STATIC train is not told to go");
    check(game.set_kind(1, 2, error), "traffic: train 1 made TRAFFIC: " + error);
    run(2.0);
    auto s = game.traffic_of(1);
    check(s && s->driven && !s->going && std::abs(place(1).speed) < 0.01f, "traffic: driven, standing till it is told to go");
    // RTS's console's "Начать движение".
    take(rec, 1);
    flag(P(Package::train_go), 1, 1);
    s = game.traffic_of(1);
    check(s && s->going, "traffic: the console's 0x4505 starts it");
    // Ticks of 0.01 s, as the server's window runs (its motion went out
    // at every tick until 2026-12-12).
    for (double t = 0.0; t < 5.0; t += 0.01) game.tick(now += 0.01);
    std::size_t positions = 0, motions = 0;
    float fastest = 0.0f;
    for (const auto& g : take(rec, 1)) {
        if (g.id == P(Package::openrts_train_motion)) ++motions;
        if (g.id != P(Package::train_pos)) continue;
        if (const auto pos = net::decode_train_pos(g.body); pos && pos->train == 1) {
            ++positions;
            fastest = (std::max)(fastest, std::abs(pos->pos.speed));
        }
    }
    check(positions >= 8 && fastest > 0.5f, "traffic: its place to the players every 0.5 s while it moves: " + std::to_string(positions) + ", " +
                                                std::to_string(fastest) + " m/s");
    check(motions >= 40 && motions <= 55, "traffic: its motion to openRTS players 10 times a second: " + std::to_string(motions));
    // Along node 1, junction 20 as it lies (branch 0), node 2 to its end:
    // its front 10 m short of end 11 (node 2's 100 m), its rear 32 m behind.
    run(70.0);
    auto p = place(1);
    check(p.node == 2 && p.offset > 50.0 && p.offset < 62.0 && std::abs(p.speed) < 0.01f, "traffic: stands 10 m short of the track's end: " + p.text());
    // Turned: rear first back over the junction to node 1, 10 m short of end 10.
    check(game.traffic_turn(1, error), "traffic: turned: " + error);
    s = game.traffic_of(1);
    check(s && s->rear_first, "traffic: goes rear first next");
    run(90.0);
    p = place(1);
    check(p.node == 1 && p.offset > 6.0 && p.offset < 16.0 && std::abs(p.speed) < 0.01f, "traffic: back, 10 m short of the other end: " + p.text());
    // Its speed by RTS's console (0x4508), to the players too.
    take(rec, 1);
    {
        net::WireWriter w;
        w.u32(1);
        w.f32(1.389f);
        w.f32(5.0f);
        w.f32(0.5f);
        w.f32(0.5f);
        game.received(2, P(Package::train_speed), w.data());
    }
    s = game.traffic_of(1);
    check(s && std::abs(s->top_speed - 5.0f) < 1e-3f && !s->own_speeds, "traffic: the console's 0x4508 sets its top speed");
    check(has(take(rec, 1), P(Package::train_speed)), "traffic: the players get its speed (0x4508)");
    // Head first again (0x4506) with a train standing ahead on node 2: it
    // stops 10 m short of that train's rear, no faster than told.
    check(game.add_train(new_train(car, 2, 80.0, 102), error) == 2u, "traffic: train 2 ahead: " + error);
    flag(P(Package::train_reverse), 1, 0);
    s = game.traffic_of(1);
    check(s && !s->rear_first, "traffic: the console's 0x4506 turns it back");
    float top = 0.0f;
    for (int i = 0; i < 1200; ++i) {
        run(0.05);
        top = (std::max)(top, std::abs(place(1).speed));
    }
    p = place(1);
    const auto ahead = place(2);
    check(top <= 5.05f, "traffic: no faster than its top speed: " + std::to_string(top));
    check(p.node == 2 && std::abs(p.speed) < 0.01f && ahead.node == 2 && ahead.offset - (p.offset + 32.0) > 6.0 && ahead.offset - (p.offset + 32.0) < 14.0,
          "traffic: stands short of the train ahead: " + p.text() + ", that train's rear " + ahead.text());
    // Coupling allowed: it creeps up and takes the cars in.
    flag(P(Package::train_allow_coupling), 1, 1);
    check(game.traffic_of(1)->couples, "traffic: the console's 0x4509 allows coupling");
    run(40.0);
    const auto listed = game.trains();
    check(listed.size() == 1 && listed.front().id == 1 && listed.front().cars == 4, "traffic: coupled to the standing train: " +
                                                                                       std::to_string(listed.size()) + " trains");
    // Stopped on the move.
    check(game.traffic_turn(1, error), "traffic: turned again");
    run(6.0);
    check(std::abs(place(1).speed) > 0.1f, "traffic: going back");
    flag(P(Package::train_go), 1, 0);
    run(20.0);
    s = game.traffic_of(1);
    check(s && !s->going && std::abs(place(1).speed) < 0.01f, "traffic: stopped by the console: " + place(1).text());
    // Another kind: left standing, the server drives it no more.
    check(game.set_kind(1, 0, error), "traffic: made STATIC: " + error);
    run(1.0);
    s = game.traffic_of(1);
    check(s && !s->driven && !s->going, "traffic: STATIC, not driven");
}

// The dispatcher's approach bell (0x45DC, 2026-12-10) on Kuban: a TRAFFIC
// train put 4 km before a home signal (its unit's UnitFlags bit 0) runs to
// it; the console hears it take the section before the signal in front of
// the home signal, then the one before the home signal itself.
void approach_bell(const std::filesystem::path& root) {
    std::string error;
    const auto data = openrts::tests::test_temp_folder("openrts_server_test_bell");
    struct Clean {
        std::filesystem::path folder;
        ~Clean() {
            std::error_code e;
            std::filesystem::remove_all(folder, e);
        }
    } clean{data};
    auto route = server::ServerRoute::load(root, "kuban_rts", error, data);
    if (!route || !route->signals()) {
        std::cout << "server content: Kuban_RTS not installed, the approach bell skipped\n";
        return;
    }
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "kuban_rts";
    options.counts = route->counts();
    options.consoles = true;
    server::GameServer game(rec, options, route->network(), route->signals());
    game.set_content(&route->vfs(), route->route_path(), &route->route_database());
    game.set_station_routes(&route->station_routes());
    {
        std::map<std::uint32_t, std::string> names;
        for (const auto& [name, item] : route->signal_names()) names.emplace(item, name);
        game.set_signal_namer([names = std::move(names)](const std::uint32_t item) {
            const auto it = names.find(item);
            return it == names.end() ? std::string{} : it->second;
        });
    }
    double now = 0.0;
    game.tick(now);
    game.connected(2, "127.0.0.1:2");
    game.received(2, P(Package::console_login), login(u"DSP"));
    take_reply(rec, 2);
    game.received(2, P(Package::snapshot), {});
    take(rec, 2);
    // The home signals' heads, from the route database.
    const auto item_unit = simulation::signal_units_by_item(route->network(), route->route_database());
    const auto& units = route->route_database().signal_units;
    std::vector<const simulation::SignalHead*> homes;
    std::set<std::uint32_t> objects_seen;
    for (const auto& head : route->signals()->heads()) {
        if (!head.placed || head.track_item >= item_unit.size() || item_unit[head.track_item] < 0) continue;
        if (!(units[static_cast<std::size_t>(item_unit[head.track_item])].flags & 1u)) continue;
        if (objects_seen.insert(head.object).second) homes.push_back(&head);
    }
    check(homes.size() >= 40, "approach bell: Kuban's home signals by the route database: " + std::to_string(homes.size()));
    std::size_t tried = 0, rung_both = 0;
    for (const auto* home : homes) {
        if (tried >= 6 || rung_both > 0) break;
        // 4 km back from it along the line, facing it.
        simulation::TrackTraveller back(route->network(), home->node, home->offset, !home->forward);
        if (!back.move(4000.0).ok()) continue;
        auto made = server::train_on_path(*route, "ED9M-0032 8 vag", "Краснодар-1 п.4 (платф) - Староминская п.3 (платф)", 201, error);
        const auto added = made ? game.add_train(std::move(*made), error) : std::nullopt;
        if (!added) break;
        std::uint32_t id = *added;
        const auto moved = server::replace_train(game, *route, *added, simulation::TrackLocation{back.node(), back.offset(), !back.forward()},
                                                 std::nullopt, &id);
        ++tried;
        std::vector<net::ConsoleApproach> bells;
        if (game.set_kind(id, 2, error) && game.traffic_go(id, true, error)) {
            for (int step = 0; step < 6000; ++step) {
                game.tick(now += 0.05);
                for (const auto& g : take(rec, 2)) {
                    if (g.id != P(Package::openrts_console_approach)) continue;
                    if (auto a = net::decode_console_approach(g.body); a && a->train == id) {
                        std::cout << "server content: approach bell after " << (step + 1) * 0.05 << " s, from node " << back.node() << " at "
                                  << back.offset() << (back.forward() ? " back" : " forward") << '\n';
                        bells.push_back(std::move(*a));
                    }
                }
                if (!bells.empty() && bells.back().section == 1) break;
            }
        }
        std::string where;
        for (const auto& t : game.trains())
            if (t.id == id) where = t.where + ", " + std::to_string(t.speed) + " m/s";
        std::cout << "server content: approach bell, train 4 km before home signal item " << home->track_item << " (" << moved << "), at the end "
                  << where << ":";
        for (const auto& b : bells)
            std::cout << " section " << int(b.section) << " " << net::to_utf8(b.station) << " " << net::to_utf8(b.signal) << ";";
        std::cout << '\n';
        if (bells.size() == 2 && bells[0].section == 2 && bells[1].section == 1 && !bells[1].signal.empty() && !bells[1].station.empty() && bells[1].item != 0 &&
            bells[0].signal == bells[1].signal)
            ++rung_both;
        check(bells.size() <= 2, "approach bell: no more than the two sections' bells for one approach");
        game.remove_train(id, error);
        take(rec, 2);
    }
    check(rung_both > 0, "approach bell: a train running to a home signal rings at the signal in front of it, then at the home signal");
}

// Couplings in a network game (testers 2026-12-12: a coupling kicked its
// driver, trains flew off): two trains of one number get cars of other uids;
// a train's owner is asked for its look once in 2 s, once more after for
// those who asked meanwhile; a cut's trains' owner is asked for their new
// state at the next step, not amid the cut's packages; a push from a train
// far off is refused, one from a train at that end goes on.
// A bogie's chocks and handbrake from the car menu (0x45FE, items 1-6):
// relayed, and kept in the train's record, so one who joins later gets
// them as they are (testers 2026-12-12: chocks its owner had taken away
// still stood on another player's screen).
void chocks_kept() {
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    game.tick(0.0);
    const auto hello = net::encode_openrts_hello();
    const auto join = [&](const server::ConnectionId c, const std::u16string& nick) {
        game.connected(c, "127.0.0.1:" + std::to_string(c));
        game.received(c, P(Package::login), login(nick));
        take_reply(rec, c);
        game.received(c, P(Package::openrts_hello), hello);
        rec.out[c].clear();
        game.received(c, P(Package::snapshot), {});
    };
    // Car 2 of train 1 as a newcomer's snapshot has it.
    const auto newcomer_car = [&](const server::ConnectionId c, const std::u16string& nick) -> std::optional<net::TrainCar> {
        join(c, nick);
        const auto read = net::read_snapshot(rec.out[c]);
        rec.out[c].clear();
        for (const auto& t : read.snapshot.trains)
            if (t.id == 1 && t.cars.size() > 1) return t.cars[1];
        return std::nullopt;
    };
    join(1, u"Alice");
    join(2, u"Bob");
    rec.out[1].clear();
    rec.out[2].clear();
    check(game.add_train(new_train(car, 1, 33.0, 7), error) == 1u, "chocks: train 1: " + error);
    check(game.assign(1, "Alice", error), "chocks: train 1 given: " + error);
    const auto act = [&](const std::uint32_t item) {
        game.received(1, P(Package::openrts_car_action),
                      net::encode_openrts_car_action({.train = 1, .car = 1, .coupling = false, .front = false, .item = item}));
    };
    const auto relayed = [&] {
        const auto got = take(rec, 2);
        return std::count_if(got.begin(), got.end(), [](const Got& g) { return g.id == P(Package::openrts_car_action); });
    };
    take(rec, 2);
    act(4); // a chock at its rear end
    act(6); // its handbrake on
    check(relayed() == 2, "chocks: both items relayed to the other player");
    auto c = newcomer_car(3, u"Carol");
    check(c && (c->flags & 0x200u) != 0 && (c->flags & 0x100u) == 0, "chocks: a newcomer gets the chock at its rear end");
    check(c && c->handbrake && *c->handbrake > 0.99f, "chocks: and its handbrake on");
    act(3); // the chock away
    act(5); // the handbrake off
    c = newcomer_car(4, u"Dave");
    check(c && (c->flags & 0x300u) == 0, "chocks: taken away, a newcomer gets none");
    check(c && c->handbrake && *c->handbrake < 0.01f, "chocks: and its handbrake off");
}

void coupling_guards() {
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
    const auto join = [&](const server::ConnectionId c, const std::u16string& nick) {
        game.connected(c, "127.0.0.1:" + std::to_string(c));
        game.received(c, P(Package::login), login(nick));
        take_reply(rec, c);
        game.received(c, P(Package::openrts_hello), hello);
        game.received(c, P(Package::snapshot), {});
        rec.out[c].clear();
    };
    join(1, u"Alice");
    join(2, u"Bob");
    check(game.add_train(new_train(car, 1, 33.0, 7), error) == 1u, "guards: train 1: " + error);
    check(game.add_train(new_train(car, 2, 99.0, 7), error) == 2u, "guards: train 2 of the same number: " + error);
    check(game.add_train(new_train(car, 3, 30.0, 8), error) == 3u, "guards: train 3: " + error);
    check(game.assign(1, "Alice", error) && game.assign(2, "Bob", error), "guards: trains 1 and 2 given: " + error);

    // The uids: the second train of number 7 moved on by 1024.
    game.connected(3, "127.0.0.1:3");
    game.received(3, P(Package::login), login(u"Carol"));
    take_reply(rec, 3);
    game.received(3, P(Package::openrts_hello), hello);
    rec.out[3].clear();
    game.received(3, P(Package::snapshot), {});
    {
        const auto read = net::read_snapshot(rec.out[3]);
        rec.out[3].clear();
        std::set<std::uint32_t> uids;
        std::size_t cars = 0;
        std::uint32_t second_front = 0;
        for (const auto& t : read.snapshot.trains) {
            for (const auto& c : t.cars) {
                uids.insert(c.uid);
                ++cars;
            }
            if (t.id == 2 && !t.cars.empty()) second_front = t.cars.front().uid;
        }
        check(read.ok() && cars == 6 && uids.size() == 6, "guards: six cars, six uids (" + std::to_string(uids.size()) + ")");
        check(second_front == ((7u << 18) | 1024u), "guards: the second train of number 7 starts at index 1024");
    }

    // The look: Alice asked once for two asks at once, once more 2 s on.
    game.received(2, P(Package::state_request), net::encode_state_request(2, 1));
    game.received(3, P(Package::state_request), net::encode_state_request(2, 1));
    const auto asks = [&](const std::vector<Got>& got) {
        return std::count_if(got.begin(), got.end(), [](const Got& g) { return g.id == P(Package::state_request); });
    };
    check(asks(take(rec, 1)) == 1, "guards: two asks for a look at once: its owner asked once");
    game.tick(now += 1.0);
    check(asks(take(rec, 1)) == 0, "guards: not again within 2 s");
    game.tick(now += 1.5);
    check(asks(take(rec, 1)) == 1, "guards: asked once more after, for the one who asked meanwhile");
    game.tick(now += 3.0);
    check(asks(take(rec, 1)) == 0, "guards: then no more");
    take(rec, 2);
    take(rec, 3);

    // A push: from Bob's train 2, 130 m off, refused; from his train 3, at
    // the end, it goes to Alice.
    const auto push = [&](const std::uint32_t pushed_car) {
        net::WireWriter w;
        w.u32(1);
        w.u32(pushed_car);
        w.f32(20000.0f);
        game.received(2, P(Package::openrts_push), w.data());
        return has(take(rec, 1), P(Package::openrts_push));
    };
    const auto front_uid = (7u << 18) | 0u;
    check(!push(front_uid), "guards: a push from a train 130 m off is refused");
    check(game.assign(3, "Bob", error), "guards: train 3 to Bob: " + error);
    take(rec, 1);
    take(rec, 2);
    check(push(front_uid), "guards: a push from a train at that end goes to its owner");

    // A cut: no state ask among its packages, both trains' at the next step.
    game.received(1, P(Package::uncouple), net::encode_uncouple({.train = 1, .car = 1, .part = 100500, .side = 0}));
    const auto state_asks = [&](const std::vector<Got>& got) {
        return std::count_if(got.begin(), got.end(), [](const Got& g) { return g.id == P(Package::openrts_state_ask); });
    };
    check(state_asks(take(rec, 1)) == 0, "guards: no state ask amid the cut");
    game.tick(now += 0.1);
    check(state_asks(take(rec, 1)) == 2, "guards: both parts' state asked for at the next step");
}

// The packet dump (PacketDump, 2026-12-12): every package as it went, in
// mp_dump.py's format; the logins' and the voice's bodies not kept; what goes
// out several at once one frame each; the RTS login reply as it went.
void packet_dump() {
    struct Frame {
        double t{};
        std::uint8_t kind{};
        std::uint32_t connection{};
        std::vector<std::uint8_t> data;
    };
    const auto read_frames = [](const std::filesystem::path& file, bool& magic) {
        std::vector<Frame> out;
        std::ifstream in(file, std::ios::binary);
        char head[8]{};
        in.read(head, 8);
        magic = in.gcount() == 8 && std::memcmp(head, "MPDUMP1", 8) == 0;
        while (in) {
            Frame f;
            std::uint32_t n = 0;
            in.read(reinterpret_cast<char*>(&f.t), 8);
            in.read(reinterpret_cast<char*>(&f.kind), 1);
            in.read(reinterpret_cast<char*>(&f.connection), 4);
            in.read(reinterpret_cast<char*>(&n), 4);
            if (!in) break;
            f.data.resize(n);
            in.read(reinterpret_cast<char*>(f.data.data()), n);
            if (!in) break;
            out.push_back(std::move(f));
        }
        return out;
    };
    const auto id_of = [](const Frame& f) { return f.data.size() >= 2 ? static_cast<std::uint16_t>(f.data[0] | (f.data[1] << 8)) : std::uint16_t{0}; };
    const auto length_of = [](const Frame& f) {
        std::uint32_t length = 0;
        if (f.data.size() >= 6) std::memcpy(&length, f.data.data() + 2, 4);
        return length;
    };
    const auto package = [](const std::uint16_t id, const std::vector<std::uint8_t>& body) {
        net::Bytes out;
        const auto length = static_cast<std::uint32_t>(body.size() + 6);
        out.push_back(static_cast<std::uint8_t>(id));
        out.push_back(static_cast<std::uint8_t>(id >> 8));
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(length >> (8 * i)));
        out.insert(out.end(), body.begin(), body.end());
        return out;
    };

    const auto folder = openrts::tests::test_temp_folder("openrts_packet_dump_test");
    server::PacketDump dump(folder);
    dump.received(1, 0x4603, net::Bytes{1, 2}); // not written: no dump yet
    std::string error;
    check(dump.start({}, error) && dump.active(), "packet dump: starts (" + error + ")");
    check(dump.file().parent_path() == folder && dump.file().extension() == ".mpdump", "packet dump: a dated file in its folder");
    dump.received(1, 0x4603, net::Bytes{1, 2, 3});
    dump.received(1, 0x4600, net::Bytes(40, 7)); // a player's login
    dump.received(2, 0x4500, net::Bytes(60, 9)); // a dispatcher's login: its password
    dump.received(1, 0x45DE, net::Bytes(300, 5)); // voice
    dump.received(1, 0x45DF, net::Bytes(12, 6)); // chat
    auto two = package(0x4610, {4, 5});
    const auto second = package(0x4612, {6});
    two.insert(two.end(), second.begin(), second.end());
    Recorder inner;
    server::DumpingTransport transport(inner, dump);
    transport.send(1, two);
    check(inner.out[1] == two, "packet dump: what is sent goes on as it was");
    dump.sent(1, net::Bytes{0x00, 0x46, 0x01, 0x00, 0x00, 0x00, 0xAA}); // the RTS login reply: no length field
    dump.sent(1, package(0x45EE, {8, 8, 8}), true);
    dump.note(1, "closed: test");
    dump.stop("the end");
    check(!dump.active(), "packet dump: stops");
    dump.received(1, 0x4603, net::Bytes{1}); // not written: stopped

    bool magic = false;
    auto frames = read_frames(dump.file(), magic);
    check(magic, "packet dump: the capture's magic");
    check(frames.size() == 12, "packet dump: 12 frames (" + std::to_string(frames.size()) + ")");
    if (frames.size() == 12) {
        check(id_of(frames[5]) == 0x45DF && length_of(frames[5]) == 18 && frames[5].data.size() == 6, "packet dump: the chat's body not kept");
        frames.erase(frames.begin() + 5);
        check(frames[0].kind == 6 && std::string(frames[0].data.begin() + 6, frames[0].data.end()).starts_with("openRTS server"),
              "packet dump: begins with a note");
        check(frames[1].kind == 0 && frames[1].connection == 1 && id_of(frames[1]) == 0x4603 && length_of(frames[1]) == 9 &&
                  frames[1].data.size() == 9 && frames[1].data[8] == 3,
              "packet dump: a package in, whole");
        check(id_of(frames[2]) == 0x4600 && length_of(frames[2]) == 46 && frames[2].data.size() == 6, "packet dump: a login's body not kept");
        check(id_of(frames[3]) == 0x4500 && length_of(frames[3]) == 66 && frames[3].data.size() == 6, "packet dump: a console login's body (password) not kept");
        check(id_of(frames[4]) == 0x45DE && length_of(frames[4]) == 306 && frames[4].data.size() == 6, "packet dump: the voice's body not kept");
        check(frames[5].kind == 1 && id_of(frames[5]) == 0x4610 && frames[5].data.size() == 8 && frames[6].kind == 1 && id_of(frames[6]) == 0x4612 &&
                  frames[6].data.size() == 7,
              "packet dump: two packages sent at once, a frame each");
        check(frames[7].kind == 1 && frames[7].data.size() == 7 && frames[7].data[6] == 0xAA, "packet dump: the login reply as it went");
        check(frames[8].kind == 4 && id_of(frames[8]) == 0x45EE && frames[8].data.size() == 9, "packet dump: by UDP, its own kind");
        check(frames[9].kind == 6 && frames[9].connection == 1 && std::string(frames[9].data.begin() + 6, frames[9].data.end()) == "closed: test",
              "packet dump: a connection's note");
        check(frames[10].kind == 6 && std::string(frames[10].data.begin() + 6, frames[10].data.end()) == "the end", "packet dump: ends with why");
        bool ordered = true;
        for (std::size_t i = 1; i < frames.size(); ++i) ordered = ordered && frames[i].t >= frames[i - 1].t;
        check(ordered, "packet dump: times in order");
    }

    // Its size limit with nothing to keep: it stops by itself and says so once.
    server::PacketDump small(folder);
    check(small.start(folder / "small.mpdump", error), "packet dump: a named file");
    small.set_limit(200);
    small.set_keep(0);
    for (int i = 0; i < 20; ++i) small.received(3, 0x4603, net::Bytes(20, 1));
    check(!small.active(), "packet dump: stops at its limit");
    const auto stopped = small.take_stopped();
    check(stopped.find("limit") != std::string::npos && small.take_stopped().empty(), "packet dump: says why once (" + stopped + ")");
    check(std::filesystem::file_size(folder / "small.mpdump") < 1024, "packet dump: not much over its limit");

    // Past its limit it goes on in a new file and keeps the newest 3 of its
    // own (2026-12-20); a dump of another run in the folder stays.
    {
        const auto other = folder / "roll_other.mpdump";
        std::ofstream(other, std::ios::binary) << "MPDUMP1";
        server::PacketDump roll(folder);
        check(roll.start(folder / "roll.mpdump", error), "packet dump rotation: starts");
        roll.set_limit(300);
        roll.set_keep(3);
        for (int i = 0; i < 60; ++i) roll.received(3, 0x4603, net::Bytes(40, static_cast<std::uint8_t>(i)));
        check(roll.active(), "packet dump rotation: still writing past the limit");
        const auto said = roll.take_stopped();
        check(said.find("goes on in") != std::string::npos, "packet dump rotation: says it went on (" + said + ")");
        std::vector<std::string> names;
        for (const auto& entry : std::filesystem::directory_iterator(folder)) {
            const auto name = entry.path().filename().string();
            if (name.starts_with("roll")) names.push_back(name);
        }
        std::sort(names.begin(), names.end());
        std::string listed;
        for (const auto& n : names) listed += n + " ";
        check(names.size() == 4 && std::filesystem::exists(other), "packet dump rotation: 3 of its own kept, another's untouched (" + listed + ")");
        check(!std::filesystem::exists(folder / "roll.mpdump"), "packet dump rotation: its oldest deleted");
        const auto current = roll.file();
        roll.stop("the end");
        bool magic = false;
        const auto frames = read_frames(current, magic);
        check(magic && !frames.empty() && frames.front().kind == 6 &&
                  std::string(frames.front().data.begin() + 6, frames.front().data.end()).find("continued from") != std::string::npos,
              "packet dump rotation: a new file begins with where it came from");
        bool sizes = true;
        for (const auto& n : names)
            if (n != "roll_other.mpdump") sizes = sizes && std::filesystem::file_size(folder / n) < 1024;
        check(sizes, "packet dump rotation: each file near its limit");
    }
}

// The network's steadiness after the event of 2026-12-19 (docs/net.md,
// "Keep-alive and drops"): a v2 client judged by its rate, not a burst; a
// flood still kicked, told once; TCP stuck while UDP comes let go; a
// train's sound values in one message to those of revision 4, packages to
// older ones, both ways; an older server's revision.
void network_steadiness() {
    namespace v2 = net::v2;
    using v2::MessageType;
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    options.protocol = 2;
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    double now = 0.0;
    game.tick(now);
    const auto type = [](const MessageType m) { return static_cast<std::uint32_t>(m); };
    const auto join = [&](const server::ConnectionId c, const std::string& nick, const std::uint32_t newest) {
        game.connected(c, "127.0.0.1:" + std::to_string(c));
        game.received_message(c, type(MessageType::hello), v2::encode(v2::Hello{.oldest = 1, .newest = newest, .program = "test", .nick = nick}));
        game.received(c, P(Package::openrts_hello), net::encode_openrts_hello(net::openrts_player_features));
        game.received(c, P(Package::player_pos), player_pos());
    };
    const auto take_messages = [&](const server::ConnectionId c, const MessageType m) {
        std::vector<v2::Message> got;
        for (auto& message : rec.messages[c])
            if (message.type == static_cast<std::uint32_t>(m)) got.push_back(std::move(message));
        rec.messages[c].clear();
        return got;
    };
    const auto count = [](const std::vector<Got>& got, const std::uint16_t id) {
        return static_cast<std::size_t>(std::count_if(got.begin(), got.end(), [&](const Got& g) { return g.id == id; }));
    };
    const auto log_has = [&](const std::string& part) {
        std::size_t n = 0;
        for (const auto& line : game.take_log()) n += line.find(part) != std::string::npos ? 1 : 0;
        return n;
    };

    // Ann (revision 4) drives; Bob (revision 4) and Cy (revision 3, v0.75.1) look on.
    join(1, "Ann", v2::revision);
    const auto a = game.add_train(new_train(car, 1, 45.0, 101), error);
    check(a && game.assign(*a, "Ann", error), "steadiness: Ann's train: " + error);
    if (!a) return;
    game.received(1, P(Package::snapshot), {});
    join(2, "Bob", v2::revision);
    game.received(2, P(Package::snapshot), {});
    join(3, "Cy", 3);
    game.received(3, P(Package::snapshot), {});
    game.tick(now += 0.1);
    for (const server::ConnectionId c : {1u, 2u, 3u}) {
        rec.out[c].clear();
        rec.messages[c].clear();
    }
    {
        const auto users = game.users();
        const auto cy = std::find_if(users.begin(), users.end(), [](const auto& u) { return u.nick == "Cy"; });
        check(cy != users.end() && cy->revision == 3, "steadiness: Cy speaks revision 3");
    }

    // 1. A new driver's train sound in one message: as it is to Bob, a
    // package a car to Cy; kept for joiners.
    v2::TrainSound sound{.train = *a};
    for (std::uint32_t c = 0; c < 2; ++c) sound.cars.push_back({.car = c, .vars = {1.0f + c, 2.0f, 3.0f}, .travelled = 10.0f * c});
    game.received_message(1, type(MessageType::train_sound), v2::encode(sound));
    {
        const auto to_bob = take_messages(2, MessageType::train_sound);
        const auto back = to_bob.size() == 1 ? v2::decode_train_sound(to_bob[0].body) : std::nullopt;
        check(back && back->train == *a && back->cars.size() == 2 && back->cars[1].vars[0] == 2.0f && count(take(rec, 2), P(Package::sound_values)) == 0,
              "steadiness: a train's sound to a revision 4 player: one message");
        const auto to_cy = take(rec, 3);
        bool both = count(to_cy, P(Package::sound_values)) == 2;
        for (const auto& g : to_cy)
            if (const auto v = net::decode_sound_values(g.body); g.id == P(Package::sound_values))
                both = both && v && v->train == *a && v->vars[0] == 1.0f + static_cast<float>(v->car) && v->travelled == 10.0f * static_cast<float>(v->car);
        check(both && take_messages(3, MessageType::train_sound).empty(), "steadiness: ...to a revision 3 player: a package a car, the same values");
        check(take(rec, 1).empty() && take_messages(1, MessageType::train_sound).empty(), "steadiness: ...not back to its driver");
    }
    // Not the sender's train: refused as its packages would be.
    game.received_message(2, type(MessageType::train_sound), v2::encode(sound));
    check(take_messages(3, MessageType::train_sound).empty() && take(rec, 3).empty() && log_has("refused") == 1,
          "steadiness: a train's sound from one who does not drive it: refused");
    // 2. An old driver (Cy's packages): to Bob as they came (he reads
    // packages), to Ann too.
    check(game.assign(*a, "Cy", error), "steadiness: the train to Cy: " + error);
    game.tick(now += 0.1);
    for (const server::ConnectionId c : {1u, 2u, 3u}) {
        rec.out[c].clear();
        rec.messages[c].clear();
    }
    game.received(3, P(Package::sound_values), net::encode_sound_values({.train = *a, .car = 1, .vars = {7.0f}}));
    check(count(take(rec, 2), P(Package::sound_values)) == 1 && take_messages(2, MessageType::train_sound).empty(),
          "steadiness: an old driver's package a car: to a revision 4 player as it came");
    check(game.assign(*a, "Ann", error), "steadiness: the train back to Ann: " + error);
    game.tick(now += 0.1);

    // 2a. A player's place in the car he rides in (revision 4, testers
    // 2026-12-21: players in a moving train jumped): to Bob with Ann's id,
    // not to Cy (revision 3: her player_pos alone), not back to her; a car
    // past the train's end or a train the server lacks dropped; train 0
    // (she left it) relayed.
    for (const server::ConnectionId c : {1u, 2u, 3u}) {
        rec.out[c].clear();
        rec.messages[c].clear();
    }
    {
        const auto ann_id = [&] {
            for (const auto& u : game.users())
                if (u.nick == "Ann") return u.id;
            return 0u;
        }();
        game.received_message(1, type(MessageType::player_place),
                              v2::encode(v2::PlayerPlace{.user = 77, .train = *a, .car = 1, .x = 0.6f, .y = 2.9f, .z = -4.0f, .heading = 1.5f}));
        const auto to_bob = take_messages(2, MessageType::player_place);
        const auto back = to_bob.size() == 1 ? v2::decode_player_place(to_bob[0].body) : std::nullopt;
        check(back && back->user == ann_id && back->train == *a && back->car == 1 && back->x == 0.6f && back->y == 2.9f && back->z == -4.0f &&
                  back->heading == 1.5f,
              "player place: to a revision 4 player, with the sender's id");
        check(take_messages(3, MessageType::player_place).empty() && take_messages(1, MessageType::player_place).empty(),
              "player place: not to a revision 3 player, not back to its sender");
        game.received_message(1, type(MessageType::player_place), v2::encode(v2::PlayerPlace{.train = *a, .car = 2}));
        game.received_message(1, type(MessageType::player_place), v2::encode(v2::PlayerPlace{.train = 999, .car = 0}));
        check(take_messages(2, MessageType::player_place).empty(), "player place: a car past the train's end, a train not there: dropped");
        game.received_message(1, type(MessageType::player_place), v2::encode(v2::PlayerPlace{}));
        const auto off = take_messages(2, MessageType::player_place);
        const auto left = off.size() == 1 ? v2::decode_player_place(off[0].body) : std::nullopt;
        check(left && left->user == ann_id && left->train == 0, "player place: off the train (train 0) relayed");
        // From Cy (revision 3) none is taken.
        game.received_message(3, type(MessageType::player_place), v2::encode(v2::PlayerPlace{.train = *a, .car = 0}));
        check(take_messages(2, MessageType::player_place).empty(), "player place: not taken from a revision 3 player");
    }

    // 3. Flood: a v2 client sending what waited after a stalled link at
    // once (12 000 packages, 6 000 of them sound) stays; a steady flood
    // (4 000 a second) does not, told once however much more comes.
    (void)game.take_log();
    for (int i = 0; i < 6000; ++i) {
        game.received(2, P(Package::player_pos), player_pos());
        game.received(2, P(Package::sound_values), net::encode_sound_values({.train = 999, .car = 0}));
    }
    check(!rec.closed.contains(2) && log_has("flooded") == 0, "steadiness: a burst after a stall (12 000 at once): no kick");
    for (int second = 0; second < 30 && !rec.closed.contains(2); ++second) {
        for (int i = 0; i < 4000; ++i) game.received(2, P(Package::player_pos), player_pos());
        game.tick(now += 1.0);
    }
    {
        const auto got = take_messages(2, MessageType::bye);
        const auto bye = got.size() == 1 ? v2::decode_bye(got[0].body) : std::nullopt;
        check(bye && bye->reason == v2::ByeReason::flooding && rec.dropped.contains(2), "steadiness: a steady flood: goodbye (flooding), let go at once");
    }
    for (int i = 0; i < 5000; ++i) game.received(2, P(Package::player_pos), player_pos());
    game.received_message(2, type(MessageType::ping), v2::encode(v2::Ping{.sequence = 1}));
    check(log_has("flooded") == 1 && take_messages(2, MessageType::bye).empty(), "steadiness: the flood told once, not a line a package");
    game.closed(2);

    // RTS's protocol keeps RTS's rule: 5 000 in 5 s.
    {
        Recorder old_rec;
        server::ServerOptions old_options = options;
        old_options.protocol = 1;
        server::GameServer old_game(old_rec, old_options, *network, nullptr);
        old_game.tick(0.0);
        old_game.connected(1, "127.0.0.1:1");
        old_game.received(1, P(Package::login), login(u"Rts"));
        old_rec.out[1].clear();
        for (int i = 0; i < 5001; ++i) old_game.received(1, P(Package::player_pos), player_pos());
        const auto& got = old_rec.out[1];
        check(got.size() >= 2 && got[got.size() - 2] == 0x06 && got.back() == 0x47 && old_rec.closed.contains(1),
              "steadiness: RTS's protocol: 5 001 in 5 s kicked as before (0x4706)");
    }

    // 4. TCP stuck while UDP comes (the event: 119 s): let go after 15 s,
    // told once; pings by TCP keep it alive; UDP alone after a silence of
    // TCP without UDP: the silence limit (45 s) alone.
    join(4, "Dee", v2::revision);
    join(5, "Eve", v2::revision);
    (void)game.take_log();
    for (int i = 0; i < 200; ++i) {
        game.received(4, P(Package::openrts_train_motion), net::encode_openrts_motion({.train = 999}), {}, 0, true);
        game.received(5, P(Package::openrts_train_motion), net::encode_openrts_motion({.train = 999}), {}, 0, true);
        if (i % 20 == 0) game.received_message(5, type(MessageType::ping), v2::encode(v2::Ping{.sequence = static_cast<std::uint64_t>(i)}));
        game.tick(now += 0.1);
    }
    {
        const auto got = take_messages(4, MessageType::bye);
        const auto bye = got.size() == 1 ? v2::decode_bye(got[0].body) : std::nullopt;
        check(bye && bye->reason == v2::ByeReason::timed_out && rec.dropped.contains(4), "steadiness: TCP silent 15 s while UDP comes: let go");
        check(!rec.closed.contains(5), "steadiness: TCP pings and UDP: stays");
        check(log_has("TCP stuck") == 1, "steadiness: TCP stuck told once");
    }
    game.closed(4);

    // 5. The same nick again (its openRTS logged in by itself): the old
    // connection let go at once, the train its own again.
    join(6, "Ann", v2::revision);
    {
        const auto got = take_messages(1, MessageType::bye);
        const auto bye = got.size() == 1 ? v2::decode_bye(got[0].body) : std::nullopt;
        check(bye && bye->reason == v2::ByeReason::taken_over && rec.dropped.contains(1), "steadiness: Ann again: the old connection let go");
        bool mine = false;
        for (const auto& g : take(rec, 6))
            if (g.id == P(Package::train_assign))
                if (const auto assign = net::decode_train_assign(g.body); assign && assign->train == *a && assign->assign.mine) mine = true;
        check(mine, "steadiness: Ann again: her train hers");
    }

    // 6. An older server (revision 3): a client of revision 4 agrees on 3
    // and its train_sound is not taken.
    {
        Recorder old_rec;
        server::ServerOptions old_options = options;
        old_options.newest_revision = 3;
        server::GameServer old_game(old_rec, old_options, *network, nullptr);
        old_game.tick(0.0);
        old_game.connected(1, "127.0.0.1:1");
        old_game.received_message(1, type(MessageType::hello), v2::encode(v2::Hello{.program = "test", .nick = "New"}));
        const auto& got = old_rec.messages[1];
        const auto w = !got.empty() ? v2::decode_welcome(got[0].body) : std::nullopt;
        check(w && w->revision == 3, "steadiness: an older server: revision 3 agreed");
    }
}

// The dispatcher's "Runs it: its player's openRTS" on a train the server
// runs: given at once to the player at its controls, with the server's
// state (testers 2026-12-13: it stood nobody's until taken away from him
// and given again).
void server_runs_given_back(const std::filesystem::path& root) {
    std::string error;
    const auto data = openrts::tests::test_temp_folder("openrts_server_test_runs");
    struct Clean {
        std::filesystem::path folder;
        ~Clean() {
            std::error_code e;
            std::filesystem::remove_all(folder, e);
        }
    } clean{data};
    auto route = server::ServerRoute::load(root, "kuban_rts", error, data);
    if (!route) {
        std::cout << "server content: Kuban_RTS not installed, the server's train given back skipped\n";
        return;
    }
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "kuban_rts";
    options.counts = route->counts();
    options.server_runs_trains = true;
    server::GameServer game(rec, options, route->network(), route->signals());
    game.set_content(&route->vfs(), route->route_path(), &route->route_database());
    double now = 0.0;
    game.tick(now);
    game.connected(1, "127.0.0.1:1");
    game.received(1, P(Package::login), login(u"Alice"));
    take_reply(rec, 1);
    game.received(1, P(Package::openrts_hello),
                  net::encode_openrts_hello(net::openrts_features | net::openrts_feature_owners | net::openrts_feature_car_view));
    rec.out[1].clear();
    // Coaches only: no DLLs, the server runs it without its DLL host.
    auto made = server::train_on_path(*route, "Con_ocean_270m_583t_11wag", "Краснодар-1 п.4 (платф) - Староминская п.3 (платф)", 101, error);
    check(made.has_value(), "server runs: coaches at a Kuban path's start: " + error);
    if (!made) return;
    const auto id = game.add_train(std::move(*made), error);
    check(id.has_value() && game.assign(*id, "Alice", error), "server runs: given to Alice: " + error);
    if (!id) return;
    check(game.server_runs(*id), "server runs: given with the setting on, the server runs it");
    const auto notes = [](const std::vector<Got>& got) {
        std::vector<net::HelperNote> out;
        for (const auto& g : got)
            if (g.id == P(Package::helper))
                if (const auto n = net::decode_helper_note(g.body)) out.push_back(*n);
        return out;
    };
    auto got = take(rec, 1);
    auto told = notes(got);
    check(told.size() == 1 && told[0].kind == net::HelperKind::helping && told[0].train == *id && told[0].user == 0 &&
              told[0].value == static_cast<std::uint8_t>(net::HelperState::owner),
          "server runs: Alice at its controls as its owner, the server running it");
    for (int i = 0; i < 10; ++i) game.tick(now += 0.05);
    take(rec, 1);

    // The coupling's items on the train it runs (testers 2026-12-23: in a
    // network game the hoses and the EP cable joined came apart again in a
    // second or two): its run's joint as the menu left it, in its car views.
    game.received(1, P(Package::snapshot), {});
    const auto ends_after = [&](const std::uint32_t car, const std::uint32_t item, const bool front, const double seconds) {
        game.received(1, P(Package::openrts_car_action),
                      net::encode_openrts_car_action({.train = *id, .car = car, .coupling = true, .front = front, .item = item}));
        int ends = -1;
        for (double t = 0.0; t < seconds; t += 0.05) {
            game.tick(now += 0.05);
            for (const auto& g : take(rec, 1))
                if (g.id == P(Package::openrts_car_view))
                    if (const auto v = net::decode_openrts_car_view(g.body); v && v->train == *id && v->car == car && v->pipe_ends)
                        ends = *v->pipe_ends;
        }
        return ends;
    };
    const auto cars = static_cast<std::uint32_t>(game.train_cars(*id).size());
    int ends = ends_after(2, 2, true, 1.0);
    check(ends >= 0 && (ends & simulation::pipe_hose_front), "server runs: the menu's brake hoses parted at a joint of the train it runs");
    ends = ends_after(2, 3, true, 1.0);
    check(ends >= 0 && !(ends & simulation::pipe_hose_front), "server runs: and joined again");
    ends = ends_after(2, 6, true, 1.0);
    check(ends >= 0 && (ends & simulation::ep_cable_front), "server runs: its EP cable parted");
    ends = ends_after(2, 7, true, 1.0);
    check(ends >= 0 && !(ends & simulation::ep_cable_front), "server runs: and joined again");
    if (cars > 1) {
        ends = ends_after(cars - 1, 18, false, 2.0);
        check(ends >= 0 && !(ends & simulation::pipe_cock_rear), "server runs: the end cock's test opens its tail's end cock");
        ends = ends_after(cars - 1, 0, false, simulation::end_cock_test_seconds);
        check(ends >= 0 && (ends & simulation::pipe_cock_rear), "server runs: and shuts it again by itself");
    }

    check(game.run_by_server(*id, false, error), "server runs: now her openRTS: " + error);
    got = take(rec, 1);
    told = notes(got);
    std::size_t ended_at = got.size(), assigned_at = got.size();
    bool state = false;
    for (std::size_t i = 0; i < got.size(); ++i) {
        if (got[i].id == P(Package::helper))
            if (const auto n = net::decode_helper_note(got[i].body); n && n->value == static_cast<std::uint8_t>(net::HelperState::ended)) ended_at = i;
        if (got[i].id == P(Package::train_assign))
            if (const auto a = net::decode_train_assign(got[i].body); a && a->train == *id && a->assign.mine) assigned_at = i;
        if (got[i].id == P(Package::openrts_train_state))
            if (const auto s = net::decode_train_state(got[i].body)) state = state || (s->train == *id && assigned_at < i);
    }
    check(!game.server_runs(*id), "server runs: her openRTS runs it now");
    check(ended_at < assigned_at && assigned_at < got.size(), "server runs: Alice off its controls, then it is hers");
    check(state, "server runs: the server's state of it after it, to go on from");
    bool hers = false;
    for (const auto& t : game.trains())
        if (t.id == *id) hers = t.owner == "Alice" && !t.by_server && t.kind == 1;
    check(hers, "server runs: train is Alice's PLAYER train");
    // Given again, it stays her openRTS's (the dispatcher's choice kept).
    check(game.assign(*id, "Alice", error) && !game.server_runs(*id), "server runs: given again, still her openRTS's: " + error);
}

// Protocol v2 revision 2 (step 3 of docs/net-protocol-v2.md): couplings and
// cuts asked of the server, which alone makes them and tells everyone, the
// asker too; refused with why (not his train, changed since, too far, no
// coupling there); an older revision's asks left.
void structure_asks() {
    namespace v2 = net::v2;
    using v2::MessageType;
    auto network = switch_track();
    const auto car = car_definition();
    Recorder rec;
    server::ServerOptions options;
    options.route_id = "testroute";
    options.description = server::game_description("TestRoute", 1);
    options.protocol = 2;
    server::GameServer game(rec, options, *network, nullptr);
    std::string error;
    double now = 0.0;
    game.tick(now);
    const auto type = [](const MessageType m) { return static_cast<std::uint32_t>(m); };
    const auto take_messages = [&](const server::ConnectionId c, const MessageType m) {
        std::vector<v2::Message> got;
        for (auto& message : rec.messages[c])
            if (message.type == static_cast<std::uint32_t>(m)) got.push_back(std::move(message));
        rec.messages[c].clear();
        return got;
    };
    const auto join = [&](const server::ConnectionId c, const std::string& nick, const std::uint32_t newest) {
        game.connected(c, "127.0.0.1:" + std::to_string(c));
        game.received_message(c, type(MessageType::hello), v2::encode(v2::Hello{.oldest = 1, .newest = newest, .program = "test", .nick = nick}));
    };
    join(1, "Ann", v2::revision);
    join(2, "Bob", v2::revision);
    join(3, "Old", 1);
    // Ann's train faces along node 1, its front at 45 m (cars 13..45 m);
    // Bob's ahead of it (48..80 m): Ann's front meets Bob's rear.
    const auto a = game.add_train(new_train(car, 1, 45.0, 101), error);
    const auto b = game.add_train(new_train(car, 1, 80.0, 102), error);
    const auto o = game.add_train(new_train(car, 2, 60.0, 103), error);
    check(a && b && o && game.assign(*a, "Ann", error) && game.assign(*b, "Bob", error) && game.assign(*o, "Old", error),
          "asks: three trains given: " + error);
    // The world once each has a train: playing.
    for (const server::ConnectionId c : {1, 2, 3}) {
        game.received(c, P(Package::snapshot), {});
        rec.out[c].clear();
        rec.messages[c].clear();
    }
    game.tick(now += 0.1);
    const auto version_of = [&](const std::uint32_t train) -> std::uint64_t {
        game.received_message(1, type(MessageType::structure_ask), v2::encode(v2::StructureAsk{.trains = {static_cast<v2::TrainId>(train)}}));
        const auto got = take_messages(1, MessageType::train_structure);
        const auto s = got.size() == 1 ? v2::decode_train_structure(got[0].body) : std::nullopt;
        return s ? s->version : 0;
    };
    // The refusal a connection got, the other messages left.
    const auto refused = [&](const server::ConnectionId c) -> std::optional<v2::StructureRefused> {
        std::optional<v2::StructureRefused> got;
        std::size_t count = 0;
        for (const auto& m : rec.messages[c])
            if (m.type == type(MessageType::structure_refused)) {
                got = v2::decode_structure_refused(m.body);
                ++count;
            }
        std::erase_if(rec.messages[c], [&](const v2::Message& m) { return m.type == type(MessageType::structure_refused); });
        return count == 1 ? got : std::nullopt;
    };
    const auto coupling = [&](const server::ConnectionId c, const std::uint32_t train, const std::uint32_t other, const bool front,
                              const bool other_front, const std::uint64_t version, const std::uint64_t other_version) {
        for (const auto x : {1, 2, 3}) {
            rec.out[x].clear();
            rec.messages[x].clear();
        }
        game.received_message(c, type(MessageType::coupling_ask),
                              v2::encode(v2::CouplingAsk{.train = static_cast<v2::TrainId>(train),
                                                         .other = static_cast<v2::TrainId>(other),
                                                         .front = front,
                                                         .other_front = other_front,
                                                         .version = version,
                                                         .other_version = other_version}));
    };
    if (!a || !b || !o) return;
    const auto va = version_of(*a);
    const auto vb = version_of(*b);
    check(va == 1 && vb == 1, "asks: both trains at version 1");

    // Bob asks for Ann's train: not his.
    coupling(2, *a, *b, true, false, va, vb);
    {
        const auto r = refused(2);
        check(r && r->reason == v2::StructureRefusal::not_yours && r->asked == MessageType::coupling_ask && v2::value(r->train) == *a,
              "asks: Bob asks to couple Ann's train: refused, not his");
        check(!has(take(rec, 1), P(Package::couple)), "asks: nothing coupled");
    }
    // Ann with a version she did not see: changed since.
    coupling(1, *a, *b, true, false, va + 5, vb);
    {
        const auto r = refused(1);
        check(r && r->reason == v2::StructureRefusal::changed, "asks: an older structure seen: refused, changed since");
    }
    // Ann's front against Bob's front: they do not face each other.
    coupling(1, *a, *b, true, true, va, vb);
    {
        const auto r = refused(1);
        check(r && r->reason == v2::StructureRefusal::too_far, "asks: ends that do not meet: refused, too far");
    }
    // Ann's train and the Old one's, on another track: too far.
    coupling(1, *a, *o, true, false, va, 0);
    {
        const auto r = refused(1);
        check(r && r->reason == v2::StructureRefusal::too_far, "asks: a train on another track: refused, too far");
    }
    // An older revision's ask: left, no answer.
    coupling(3, *o, *b, true, false, 0, 0);
    check(rec.messages[3].empty() && !has(take(rec, 2), P(Package::couple)), "asks: revision 1's ask left");

    // Ann's front to Bob's rear: coupled on the server, told to all, Ann
    // too; the structures: Ann's 4 cars at version 2, Bob's gone.
    coupling(1, *a, *b, true, false, va, vb);
    {
        check(!refused(1).has_value(), "asks: Ann's coupling not refused");
        const auto ann = take(rec, 1);
        const auto bob = take(rec, 2);
        const auto old = take(rec, 3);
        check(has(ann, P(Package::couple)) && has(bob, P(Package::couple)) && has(old, P(Package::couple)),
              "asks: the coupling to everyone, the asker too");
        std::optional<v2::TrainStructure> s;
        for (auto& m : rec.messages[1])
            if (m.type == type(MessageType::train_structure)) s = v2::decode_train_structure(m.body);
        bool gone = false;
        for (auto& m : rec.messages[1])
            if (m.type == type(MessageType::train_gone))
                if (const auto g = v2::decode_train_gone(m.body)) gone = gone || v2::value(g->train) == *b;
        rec.messages[1].clear();
        check(s && v2::value(s->train) == *a && s->version == 2 && s->cars.size() == 4, "asks: Ann's train at version 2 with 4 cars");
        check(gone, "asks: Bob's train gone");
    }
    // The same coupling asked again (Bob's would be the second): no train.
    coupling(1, *a, *b, true, false, 2, vb);
    {
        const auto r = refused(1);
        check(r && r->reason == v2::StructureRefusal::no_train, "asks: asked again after it was made: refused, no such train");
    }

    // The cuts: before car 0 none; by Bob (in Ann's train now? his train
    // went into hers: not his); Ann's before car 2: cut, told to all, her
    // too, and no local id named back.
    const auto cut = [&](const server::ConnectionId c, const std::uint32_t train, const std::uint32_t at, const std::uint64_t version) {
        for (const auto x : {1, 2, 3}) {
            rec.out[x].clear();
            rec.messages[x].clear();
        }
        game.received_message(c, type(MessageType::cut_ask),
                              v2::encode(v2::CutAsk{.train = static_cast<v2::TrainId>(train), .car = at, .close_cocks = true, .keep_open = true,
                                                    .version = version}));
    };
    cut(1, *a, 0, 2);
    {
        const auto r = refused(1);
        check(r && r->reason == v2::StructureRefusal::no_cut && r->asked == MessageType::cut_ask, "asks: a cut before car 0: refused, none there");
    }
    cut(1, *a, 2, 1);
    {
        const auto r = refused(1);
        check(r && r->reason == v2::StructureRefusal::changed, "asks: a cut of the train as it was: refused, changed since");
    }
    cut(1, *a, 2, 2);
    {
        check(!refused(1).has_value(), "asks: Ann's cut not refused");
        const auto ann = take(rec, 1);
        const auto bob = take(rec, 2);
        check(has(ann, P(Package::uncouple)) && has(bob, P(Package::uncouple)), "asks: the cut to everyone, the asker too");
        check(!has(ann, P(Package::train_id)), "asks: no local part id named back");
        std::size_t structures = 0;
        for (auto& m : rec.messages[1])
            if (m.type == type(MessageType::train_structure))
                if (const auto s = v2::decode_train_structure(m.body); s && s->cars.size() == 2) ++structures;
        check(structures == 2, "asks: both parts' structures, 2 cars each");
    }
}

// The PROXY protocol (proxy_protocol.hpp, 2026-12-21): versions 1 and 2,
// IPv4 and IPv6, the proxy's own connections, broken headers; read only
// from a trusted proxy and required from it, the client's own address for
// the game; and each connection's traffic counted (the window's players).
void proxy_protocol() {
    using server::ProxyHeader;
    using Status = ProxyHeader::Status;
    const auto bytes = [](const std::string_view text) { return net::Bytes(text.begin(), text.end()); };
    const auto parse = [&](const std::string_view text) { return server::parse_proxy_header(bytes(text)); };
    {
        const auto h = parse("PROXY TCP4 203.0.113.7 10.97.0.2 51234 800\r\nrest");
        check(h.status == Status::ok && h.version == 1 && h.size == 44 && h.address == "203.0.113.7:51234" && !h.local && !h.loopback,
              "proxy v1: TCP4 read, its size, the client's address: " + h.address + " " + h.error);
        const auto six = parse("PROXY TCP6 2001:db8::5 2001:db8::1 4000 800\r\n");
        check(six.status == Status::ok && six.address == "2001:db8::5:4000", "proxy v1: TCP6: " + six.address + " " + six.error);
        const auto unknown = parse("PROXY UNKNOWN\r\n");
        check(unknown.status == Status::ok && unknown.local && unknown.address.empty() && unknown.size == 15, "proxy v1: UNKNOWN: the proxy's own");
        check(parse("PROXY TCP4 127.0.0.1 127.0.0.1 1 2\r\n").loopback, "proxy v1: a loopback client marked");
        check(parse("PROXY TCP4 1.2.3").status == Status::incomplete && parse("PRO").status == Status::incomplete, "proxy v1: cut short: more to come");
        check(parse("PROXY TCP4 1.2.3.400 5.6.7.8 1 2\r\n").status == Status::invalid, "proxy v1: an address that does not read");
        check(parse("PROXY TCP4 1.2.3.4 5.6.7.8 70000 2\r\n").status == Status::invalid, "proxy v1: a port past 65535");
        check(parse("PROXY TCP4 1.2.3.4 5.6.7.8 1 2\n").status == Status::invalid, "proxy v1: no CR before LF");
        check(parse("PROXY TCP4 2001:db8::5 5.6.7.8 1 2\r\n").status == Status::invalid, "proxy v1: an IPv6 address as TCP4");
        check(parse("PROXY " + std::string(120, 'x')).status == Status::invalid, "proxy v1: a line past 107 bytes");
        check(parse("PROXY TCP5 1.2.3.4 5.6.7.8 1 2\r\n").status == Status::invalid, "proxy v1: an unknown protocol");
    }
    {
        const std::uint8_t sig[12] = {0x0D, 0x0A, 0x0D, 0x0A, 0x00, 0x0D, 0x0A, 0x51, 0x55, 0x49, 0x54, 0x0A};
        const auto v2 = [&](const std::uint8_t command, const std::uint8_t family, const net::Bytes& body, const std::size_t said = SIZE_MAX) {
            net::Bytes b(sig, sig + 12);
            b.push_back(command);
            b.push_back(family);
            const auto length = said == SIZE_MAX ? body.size() : said;
            b.push_back(static_cast<std::uint8_t>(length >> 8));
            b.push_back(static_cast<std::uint8_t>(length & 0xFF));
            b.insert(b.end(), body.begin(), body.end());
            return b;
        };
        // IPv4: 198.51.100.9:40000 -> 10.97.0.2:800, and a TLV after (skipped).
        net::Bytes four = {198, 51, 100, 9, 10, 97, 0, 2, 0x9C, 0x40, 0x03, 0x20};
        auto h = server::parse_proxy_header(v2(0x21, 0x11, four));
        check(h.status == Status::ok && h.version == 2 && h.size == 28 && h.address == "198.51.100.9:40000" && !h.local,
              "proxy v2: IPv4 read: " + h.address + " " + h.error);
        auto with_tlv = four;
        for (const std::uint8_t b : {0x04, 0x00, 0x02, 0xAB, 0xCD}) with_tlv.push_back(b);
        auto framed = v2(0x21, 0x11, with_tlv);
        framed.push_back('X'); // the client's first byte
        h = server::parse_proxy_header(framed);
        check(h.status == Status::ok && h.size == 33 && h.address == "198.51.100.9:40000", "proxy v2: its TLVs skipped, its size whole");
        net::Bytes six(36, 0);
        six[0] = 0x20;
        six[1] = 0x01;
        six[2] = 0x0D;
        six[3] = 0xB8;
        six[15] = 0x05;
        six[32] = 0x0F;
        six[33] = 0xA0;
        h = server::parse_proxy_header(v2(0x21, 0x21, six));
        check(h.status == Status::ok && h.address == "2001:db8::5:4000", "proxy v2: IPv6 read: " + h.address + " " + h.error);
        h = server::parse_proxy_header(v2(0x20, 0x00, {}));
        check(h.status == Status::ok && h.local && h.size == 16, "proxy v2: LOCAL, the proxy's own (a health check)");
        h = server::parse_proxy_header(v2(0x21, 0x31, net::Bytes(216, 0)));
        check(h.status == Status::ok && h.local, "proxy v2: a Unix socket: no client's address");
        auto loop = four;
        loop[0] = 127;
        check(server::parse_proxy_header(v2(0x21, 0x11, loop)).loopback, "proxy v2: a loopback client marked");
        check(server::parse_proxy_header(v2(0x31, 0x11, four)).status == Status::invalid, "proxy v2: version 3 refused");
        check(server::parse_proxy_header(v2(0x22, 0x11, four)).status == Status::invalid, "proxy v2: an unknown command refused");
        check(server::parse_proxy_header(v2(0x21, 0x11, net::Bytes(4, 1))).status == Status::invalid, "proxy v2: too short for IPv4");
        check(server::parse_proxy_header(v2(0x21, 0x11, {}, 2000)).status == Status::invalid, "proxy v2: a length past the limit");
        auto cut = v2(0x21, 0x11, four);
        cut.resize(20);
        check(server::parse_proxy_header(cut).status == Status::incomplete, "proxy v2: cut short: more to come");
        cut.resize(8);
        check(server::parse_proxy_header(cut).status == Status::incomplete, "proxy v2: its signature cut short: more to come");
        // An RTS package, a v2 preamble: no header.
        check(server::parse_proxy_header(net::Bytes{0x00, 0x45, 0x0A, 0x00, 0x00, 0x00}).status == Status::invalid &&
                  server::parse_proxy_header(net::Bytes{0x6F, 0x52, 0x0E, 0x00, 0x00, 0x00, 'o', 'p'}).status == Status::invalid,
              "proxy: an RTS package or openRTS's preamble is no header");
    }
    {
        server::ProxyTrust trust;
        std::string error;
        server::ProxyTrust::Address a{};
        check(trust.set("10.97.0.1, ::1", error) && trust.text() == "10.97.0.1, ::1", "proxy trust: two addresses: " + error);
        check(server::ProxyTrust::read_address("10.97.0.1", a) && trust.trusts(a), "proxy trust: the tunnel's address trusted");
        check(server::ProxyTrust::read_address("10.97.0.2", a) && !trust.trusts(a), "proxy trust: another address not");
        check(server::ProxyTrust::read_address("::ffff:10.97.0.1", a) && trust.trusts(a), "proxy trust: as IPv4-mapped IPv6 too");
        check(server::ProxyTrust::read_address("::1", a) && trust.trusts(a), "proxy trust: IPv6");
        check(!trust.set("10.97.0.300", error) && !error.empty() && !trust.empty(), "proxy trust: an address that does not read refused, the list kept");
    }
    // Over TCP: trusted (127.0.0.1) and not.
    const auto raw = [](const std::uint16_t port, const net::Bytes& data) {
#ifdef _WIN32
        const SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
        const int s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#endif
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        at.sin_port = htons(port);
        if (::connect(s, reinterpret_cast<const sockaddr*>(&at), sizeof at) == 0)
            ::send(s, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()), 0);
        return s;
    };
    const auto shut = [](const auto s) {
#ifdef _WIN32
        closesocket(s);
#else
        ::close(s);
#endif
    };
    const auto collect = [](server::TcpServer& tcp, std::vector<server::NetEvent>& seen, const auto& ready) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!ready() && std::chrono::steady_clock::now() < until) {
            for (auto& e : tcp.take_events()) seen.push_back(std::move(e));
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };
    // A package of 6 bytes alone (RTS's head, no body): 0x4700.
    const net::Bytes package = {0x00, 0x47, 0x06, 0x00, 0x00, 0x00};
    {
        server::TcpServer tcp;
        tcp.set_protocol(1);
        server::ProxyTrust trust;
        std::string error;
        check(trust.set("127.0.0.1", error), "proxy over TCP: trust set: " + error);
        tcp.set_proxy_trust(std::move(trust));
        if (!tcp.listen(0, error, true)) {
            check(false, "proxy over TCP: listen: " + error);
            return;
        }
        auto sent = bytes("PROXY TCP4 198.51.100.9 10.97.0.2 40000 800\r\n");
        sent.insert(sent.end(), package.begin(), package.end());
        const auto s = raw(tcp.port(), sent);
        std::vector<server::NetEvent> seen;
        const auto count = [&](const server::NetEvent::Kind kind) {
            return static_cast<std::size_t>(std::count_if(seen.begin(), seen.end(), [&](const auto& e) { return e.kind == kind; }));
        };
        collect(tcp, seen, [&] { return count(server::NetEvent::Kind::package) >= 1; });
        std::string address;
        server::ConnectionId id = 0;
        for (const auto& e : seen)
            if (e.kind == server::NetEvent::Kind::connected) {
                address = e.address;
                id = e.connection;
            }
        check(address == "198.51.100.9:40000" && count(server::NetEvent::Kind::package) == 1,
              "proxy over TCP: from the trusted proxy the client's own address, its first package after the header: " + address);
        // Its traffic: the package in (the header is not the game's), one out.
        tcp.send(id, net::Bytes{0x01, 0x47, 0x06, 0x00, 0x00, 0x00});
        server::ConnectionTraffic traffic{};
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < until) {
            for (const auto& t : tcp.traffic())
                if (t.connection == id) traffic = t;
            if (traffic.packets_out == 1) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        check(traffic.bytes_in == 6 && traffic.packets_in == 1 && traffic.bytes_out == 6 && traffic.packets_out == 1,
              "traffic: the connection's bytes and packets each way counted (" + std::to_string(traffic.bytes_in) + " in, " +
                  std::to_string(traffic.packets_in) + " packets in, " + std::to_string(traffic.bytes_out) + " out)");
        shut(s);
        // From the trusted proxy without a header: not let in, one note.
        seen.clear();
        const auto bare = raw(tcp.port(), package);
        collect(tcp, seen, [&] { return count(server::NetEvent::Kind::note) >= 1; });
        std::string note;
        for (const auto& e : seen)
            if (e.kind == server::NetEvent::Kind::note) note = e.why;
        check(count(server::NetEvent::Kind::connected) == 0 && note.find("no PROXY header") != std::string::npos,
              "proxy over TCP: the trusted proxy without a header: closed, not a player, a note: " + note);
        shut(bare);
        tcp.stop();
    }
    {
        // A proxy not trusted (only 10.97.0.1 is): its header is not read,
        // its address stays the socket's; the header is not a package either.
        server::TcpServer tcp;
        tcp.set_protocol(1);
        server::ProxyTrust trust;
        std::string error;
        (void)trust.set("10.97.0.1", error);
        tcp.set_proxy_trust(std::move(trust));
        if (!tcp.listen(0, error, true)) {
            check(false, "proxy over TCP: listen: " + error);
            return;
        }
        auto sent = bytes("PROXY TCP4 198.51.100.9 10.97.0.2 40000 800\r\n");
        sent.insert(sent.end(), package.begin(), package.end());
        const auto s = raw(tcp.port(), sent);
        std::vector<server::NetEvent> seen;
        collect(tcp, seen, [&] {
            return std::any_of(seen.begin(), seen.end(), [](const auto& e) { return e.kind == server::NetEvent::Kind::closed; });
        });
        std::string address;
        bool package_seen = false;
        for (const auto& e : seen) {
            if (e.kind == server::NetEvent::Kind::connected) address = e.address;
            if (e.kind == server::NetEvent::Kind::package) package_seen = true;
        }
        check(address.rfind("127.0.0.1:", 0) == 0 && !package_seen,
              "proxy over TCP: from an untrusted address the header is not taken: its own address, no package: " + address);
        shut(s);
        tcp.stop();
    }
}

// Novokuznetsk's Тальжино — Томусинская (testers 2026-12-21): a train sent
// from Томусинская's track 2 onto the stretch's track 2 the wrong way by the
// station routes ("Н2 => НД Тальжино"), the next station's reception queued
// but held back by the exit ("hold the next"): the stretch's wrong-way block
// signals (manual units in the route database) open, showing a proceed over
// the free stretch, up to Тальжино's НД, which stays shut. Before, they
// stood at STOP_AND_PROCEED (no cab codes) till the reception was set. The
// right way's exit (Тальжино "Ч2 => Ч Томусинская") ends where it did.
void wrong_track_novokuznetsk(const std::filesystem::path& root) {
    std::string error;
    const auto data = openrts::tests::test_temp_folder("openrts_server_test_wrong_track");
    struct Clean {
        std::filesystem::path folder;
        ~Clean() {
            std::error_code e;
            std::filesystem::remove_all(folder, e);
        }
    } clean{data};
    auto route = server::ServerRoute::load(root, "Novokuznetsk", error, data);
    if (!route || !route->signals()) {
        std::cout << "server content: Novokuznetsk not installed, the wrong-track run skipped\n";
        return;
    }
    auto* signals = route->signals();
    const auto& routes = route->station_routes();
    const auto find = [&](const std::string& station, const std::string& name) -> const server::StationRoutes::Route* {
        for (const auto& r : routes.routes())
            if (r.data->station == station && r.data->name == name) return &r;
        return nullptr;
    };
    const auto* exit_route = find("Томусинская", "Н2 => НД Тальжино");
    const auto* reception_route = find("Тальжино", "НД => 2 путь");
    const auto* right_route = find("Тальжино", "Ч2 => Ч Томусинская");
    const auto* exit_leg = exit_route ? routes.leg_of(*exit_route, false) : nullptr;
    const auto* reception_leg = reception_route ? routes.leg_of(*reception_route, false) : nullptr;
    const auto* right_leg = right_route ? routes.leg_of(*right_route, false) : nullptr;
    if (!exit_leg || !reception_leg || !right_leg) {
        std::cout << "server content: Novokuznetsk's Тальжино — Томусинская routes not found, the wrong-track run skipped\n";
        return;
    }
    // The stretch's track 2 from Томусинская's exit to Тальжино's point, and
    // its train signals facing a train run that way; Тальжино's НД.
    simulation::PathPlan plan;
    plan.start = *exit_leg->at(exit_leg->length());
    const auto far = reception_leg->at(0.0);
    plan.points = {{.kind = simulation::PlanPointKind::end, .node = far->node, .offset = far->offset}};
    const auto stretch = simulation::build_route(route->network(), plan);
    check(stretch.ok() && stretch.legs[0].length() > 9000.0, "Novokuznetsk: the stretch's track 2 laid");
    if (!stretch.ok()) return;
    const auto facing_units = [&](const simulation::RouteLeg& way, const double from, const double to) {
        std::vector<std::uint32_t> out;
        for (const auto& head : signals->heads()) {
            if (!head.placed || !head.type || head.type->function != formats::SignalFunction::normal) continue;
            std::size_t span = 0;
            const auto at = way.locate(head.node, head.offset, 0, &span);
            if (!at || *at < from || *at > to || span >= way.spans.size() || way.spans[span].forward != head.forward) continue;
            if (const auto unit = signals->unit_of_item(head.track_item)) out.push_back(*unit);
        }
        return out;
    };
    const auto block = facing_units(stretch.legs[0], 0.0, stretch.legs[0].length());
    const auto home = facing_units(*reception_leg, 0.0, 100.0);
    check(block.size() >= 3 && home.size() == 1, "Novokuznetsk: the stretch's wrong-way signals and Тальжино's НД found: " + std::to_string(block.size()));
    for (const auto unit : block) check(signals->unit_mode(unit) == simulation::UnitMode::manual, "Novokuznetsk: the wrong way's block signals manual by the route database");
    if (home.empty()) return;

    Recorder rec;
    server::ServerOptions options;
    options.route_id = "novokuznetsk";
    options.counts = route->counts();
    options.consoles = true;
    server::GameServer game(rec, options, route->network(), signals);
    game.set_content(&route->vfs(), route->route_path(), &route->route_database());
    game.set_station_routes(&routes);
    double now = 0.0;
    game.tick(now);
    // A train 40 m before Томусинская's Н2, facing the stretch.
    auto made = server::train_at(*route, "rzd_splotka_tepl11_1vag_135t_21m", *exit_leg->at(1600.0), 2001, error);
    const auto id = made ? game.add_train(std::move(*made), error) : std::nullopt;
    check(id.has_value(), "Novokuznetsk: an engine on Томусинская's track 2: " + error);
    if (!id) return;
    game.tick(now += 0.05);
    const auto exit = game.add_segment({.train = *id, .route = exit_route->data->id, .hold = true}, error);
    const auto reception = game.add_segment({.train = *id, .route = reception_route->data->id}, error);
    check(exit && reception, "Novokuznetsk: the wrong-way exit, holding the next, and the reception queued: " + error);
    for (int i = 0; i < 20; ++i) game.tick(now += 0.05);
    const auto list = game.segments();
    check(list.size() == 2 && list[1].state == 0, "Novokuznetsk: the reception waits for the exit");
    const auto leg = game.route_leg(*id);
    check(leg && leg->length() > stretch.legs[0].length(), "Novokuznetsk: the train's route goes on over the stretch: " +
                                                                std::to_string(leg ? leg->length() : 0.0) + " m");
    std::size_t open = 0, proceed = 0;
    for (const auto unit : block) {
        open += signals->unit_mode(unit) == simulation::UnitMode::open ? 1 : 0;
        proceed += signals->unit_aspect(unit) > formats::SignalAspect::stop_and_proceed ? 1 : 0;
    }
    check(open == block.size() && proceed == block.size(), "Novokuznetsk: every wrong-way block signal open, showing a proceed: " +
                                                              std::to_string(open) + ", " + std::to_string(proceed) + " of " +
                                                              std::to_string(block.size()));
    check(signals->unit_mode(home.front()) == simulation::UnitMode::manual, "Novokuznetsk: Тальжино's НД stays shut");
    // The right way's exit: its block signals automatic, its route ends at
    // the exit as before.
    check(game.remove_train(*id, error), "Novokuznetsk: the first train removed: " + error);
    game.tick(now += 0.05);
    auto right = server::train_at(*route, "rzd_splotka_tepl11_1vag_135t_21m", *right_leg->at(1350.0), 2002, error);
    const auto right_id = right ? game.add_train(std::move(*right), error) : std::nullopt;
    check(right_id.has_value(), "Novokuznetsk: an engine on Тальжино's track 2: " + error);
    if (!right_id) return;
    game.tick(now += 0.05);
    check(game.add_segment({.train = *right_id, .route = right_route->data->id}, error).has_value(), "Novokuznetsk: the right way's exit queued: " + error);
    for (int i = 0; i < 20; ++i) game.tick(now += 0.05);
    const auto right_way = game.route_leg(*right_id);
    check(right_way && right_way->length() < right_leg->length() - 1000.0, "Novokuznetsk: the right way's route ends at the exit: " +
                                                                              std::to_string(right_way ? right_way->length() : 0.0) + " m");
}

int main(int argc, char** argv) {
    // The checks read the server's messages in English (they are Russian by
    // default, 2026-12-03).
    ui::set_ui_language(ui::UiLanguage::english);
    if (argc > 1) {
        content(argv[1]);
        session(argv[1]);
        session_car_data(argv[1]);
        approach_bell(argv[1]);
        server_runs_given_back(argv[1]);
        wrong_track_novokuznetsk(argv[1]);
        if (failures == 0) std::cout << "server content: all checks passed\n";
        return failures == 0 ? 0 : 1;
    }
    route_database();
    placement_format();
    game();
    helpers();
    handover();
    handover_cut_owner_part();
    cut_cars_static();
    came_up();
    owners();
    fast_positions();
    car_identity();
    car_data_on_server();
    station_segments();
    segment_waits();
    retarders();
    industry();
    traffic();
    own_trains_move_once();
    server_trains_meet_players();
    stamped_packages();
    nobodys_cars_on_the_server();
    hand_route();
    map_routes();
    diamond_routes();
    section_hold();
    wrong_track_stretch();
    protocol_v2();
    mods_messages();
    world_for_joiners();
    network_steadiness();
    structure_asks();
    over_tcp(1);
    over_tcp(2);
    transport_steadiness();
    bots_over_a_slow_link();
    bots_drive_server_trains();
    over_udp();
    chat_voice();
    selector_voice();
    radio_call();
    voice_records();
    coupling_guards();
    chocks_kept();
    packet_dump();
    proxy_protocol();
    if (failures == 0) std::cout << "server: all checks passed\n";
    return failures == 0 ? 0 : 1;
}
