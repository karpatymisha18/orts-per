#pragma once

#include <cstdint>

namespace openrts::signalling {

// Arrival proving relay (ФП) for two consecutive НАБ track circuits.
// One detector is used per direction/entry signal. Occupancy must come
// from the server's actual track-circuit state, never from train proximity.
class NabArrivalDetector {
public:
    enum class Phase : std::uint8_t { idle, first, overlap, proved };
    struct Update {
        Phase phase = Phase::idle;
        bool arrival_proved = false;
        bool newly_proved = false;
    };

    [[nodiscard]] Update observe(bool first_occupied, bool second_occupied, bool pedal_seen = true) noexcept;
    void reset() noexcept;
    [[nodiscard]] Phase phase() const noexcept { return phase_; }
    [[nodiscard]] bool arrival_proved() const noexcept { return phase_ == Phase::proved; }

private:
    Phase phase_ = Phase::idle;
    bool reported_ = false;
};

} // namespace openrts::signalling
