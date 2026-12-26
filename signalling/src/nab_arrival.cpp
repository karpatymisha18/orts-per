#include <openrts/signalling/nab_arrival.hpp>

namespace openrts::signalling {

NabArrivalDetector::Update NabArrivalDetector::observe(const bool first, const bool second, const bool pedal_seen) noexcept {
    bool newly_proved = false;
    switch (phase_) {
    case Phase::idle:
        if (first && !second) phase_ = Phase::first;
        break;
    case Phase::first:
        if (first && second) phase_ = Phase::overlap;
        else if (!first) phase_ = Phase::idle; // skipped overlap or a short shunt
        break;
    case Phase::overlap:
        if (!first && second) {
            phase_ = Phase::proved;
            newly_proved = true;
        } else if (!first && !second) {
            phase_ = Phase::idle; // both cleared without the required third tact
        } else if (first && !second) {
            phase_ = Phase::first; // second dropped first; wait for a new overlap
        }
        break;
    case Phase::proved:
        // ФП is held until the dispatcher sends НДП/ЧДП or uses the sealed НИФП/ЧИФП circuit.
        break;
    }
    const bool proved = phase_ == Phase::proved && pedal_seen;
    const bool new_proof = proved && !reported_;
    if (proved) reported_ = true;
    return {phase_, proved, new_proof};
}

void NabArrivalDetector::reset() noexcept {
    phase_ = Phase::idle;
    reported_ = false;
}

} // namespace openrts::signalling
