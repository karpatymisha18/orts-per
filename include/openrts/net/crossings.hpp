#pragma once

#include <cstdint>
#include <optional>

#include <openrts/net/wire.hpp>

namespace openrts::net {

// Requests are validated and applied by the server. Clients render only the
// replicated CrossingStatePacket; they do not make authoritative decisions.
enum class CrossingCommandKind : std::uint8_t {
    automatic = 0,
    manual_close = 1,
    manual_open = 2,
    emergency_open = 3,
    reset_emergency = 4,
    zg_enable = 5,
    zg_disable = 6,
    protect_signals = 7,
    manual_enable = 8,
    mode_approach = 9,
    mode_rts = 10,
};

struct CrossingCommand {
    std::uint32_t uid{};
    CrossingCommandKind command = CrossingCommandKind::automatic;
};

enum CrossingStateFlag : std::uint8_t {
    crossing_occupied = 1u << 0,
    crossing_train_approaching = 1u << 1,
    crossing_train_in_signal_zone = 1u << 2,
    crossing_zg_enabled = 1u << 3,
    crossing_signal_blocked = 1u << 4,
    crossing_emergency = 1u << 5,
    crossing_manual = 1u << 6,
    crossing_route_reserved = 1u << 7,
};

enum class CrossingGlyphKind : std::uint8_t { railway_crossing = 1 }; // common railway crossing diagram glyph

enum CrossingDirectionFlag : std::uint8_t {
    crossing_even_direction = 1u << 0,
    crossing_odd_direction = 1u << 1,
    crossing_station = 1u << 2, // the crossing is on a station platform track
};

struct CrossingStatePacket {
    std::uint32_t uid{};
    std::uint8_t state{};       // 0 open, 1 warned, 2 closed
    std::uint8_t flags{};       // CrossingStateFlag
    std::uint8_t directions{};  // CrossingDirectionFlag: even, odd, station-track
    float barrier_position{};   // 0 open .. 1 closed
    float close_remaining{};
    float approach_distance = -1.0f; // metres; -1 when no approaching train is tracked
    CrossingGlyphKind glyph = CrossingGlyphKind::railway_crossing;
};

[[nodiscard]] inline Bytes encode_crossing_command(const CrossingCommand& command) {
    WireWriter w;
    w.u32(command.uid);
    w.u8(static_cast<std::uint8_t>(command.command));
    return w.take();
}

[[nodiscard]] inline std::optional<CrossingCommand> decode_crossing_command(ByteView body) {
    WireReader r(body);
    CrossingCommand out;
    out.uid = r.u32();
    const auto command = r.u8();
    const bool global_mode = command == static_cast<std::uint8_t>(CrossingCommandKind::mode_approach) ||
                             command == static_cast<std::uint8_t>(CrossingCommandKind::mode_rts);
    if (!r.ok() || !r.at_end() || (out.uid == 0 && !global_mode) ||
        command > static_cast<std::uint8_t>(CrossingCommandKind::mode_rts)) return std::nullopt;
    out.command = static_cast<CrossingCommandKind>(command);
    return out;
}

[[nodiscard]] inline Bytes encode_crossing_state(const CrossingStatePacket& state) {
    WireWriter w;
    w.u32(state.uid);
    w.u8(state.state);
    w.u8(state.flags);
    w.u8(state.directions);
    w.f32(state.barrier_position);
    w.f32(state.close_remaining);
    w.f32(state.approach_distance);
    w.u8(static_cast<std::uint8_t>(state.glyph));
    return w.take();
}

[[nodiscard]] inline std::optional<CrossingStatePacket> decode_crossing_state(ByteView body) {
    WireReader r(body);
    CrossingStatePacket out;
    out.uid = r.u32();
    out.state = r.u8();
    out.flags = r.u8();
    out.directions = r.u8();
    out.barrier_position = r.f32();
    out.close_remaining = r.f32();
    if (r.ok() && !r.at_end()) out.approach_distance = r.f32();
    if (r.ok() && !r.at_end()) out.glyph = static_cast<CrossingGlyphKind>(r.u8());
    if (!r.ok() || !r.at_end() || out.uid == 0 || out.state > 2 ||
        out.barrier_position < 0.0f || out.barrier_position > 1.0f || out.close_remaining < 0.0f || out.approach_distance < -1.0f || out.glyph != CrossingGlyphKind::railway_crossing)
        return std::nullopt;
    return out;
}

} // namespace openrts::net
