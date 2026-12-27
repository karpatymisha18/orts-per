#include <openrts/signalling/nab_arrival.hpp>
#include <cassert>
using openrts::signalling::NabArrivalDetector;

int main() {
    NabArrivalDetector d;
    // A short shunt on 1ІД cannot prove arrival.
    assert(!d.observe(true, false).arrival_proved);
    assert(!d.observe(false, false).arrival_proved);
    assert(d.phase() == NabArrivalDetector::Phase::idle);

    // A skipped overlap is rejected.
    d.observe(true, false);
    assert(!d.observe(false, true).arrival_proved);
    assert(d.phase() == NabArrivalDetector::Phase::idle);

    // The three required tacts.
    d.observe(true, false);
    assert(!d.observe(true, true).newly_proved);
    const auto circuits_done = d.observe(false, true, false);
    assert(!circuits_done.newly_proved && !circuits_done.arrival_proved); // circuits alone do not light ФП
    const auto proved = d.observe(false, true, true); // the separate physical pedal has now operated
    assert(proved.newly_proved && proved.arrival_proved);
    assert(d.phase() == NabArrivalDetector::Phase::proved);
    assert(!d.observe(false, true, true).newly_proved); // one-shot event
    assert(d.arrival_proved());

    // ФП stays latched even after both circuits clear; НДП/ЧДП resets it explicitly.
    assert(d.observe(false, false).arrival_proved);
    assert(d.phase() == NabArrivalDetector::Phase::proved);
    d.reset();
    assert(!d.arrival_proved());
    assert(d.phase() == NabArrivalDetector::Phase::idle);

    // If 2ІД drops before 1ІД, the sequence is not accepted.
    d.observe(true, false);
    d.observe(true, true);
    assert(!d.observe(true, false).arrival_proved);
    assert(d.phase() == NabArrivalDetector::Phase::first);

    // The physical pedal may operate before the three-tact circuit sequence;
    // its latched state must still allow ФП when the sequence completes.
    NabArrivalDetector pedal_first;
    assert(!pedal_first.observe(true, false, true).arrival_proved);
    assert(!pedal_first.observe(true, true, true).arrival_proved);
    const auto pedal_first_proof = pedal_first.observe(false, true, true);
    assert(pedal_first_proof.newly_proved && pedal_first_proof.arrival_proved);
    return 0;
}
