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

    // The three required tacts alone prove arrival; no pedal is involved.
    d.observe(true, false);
    assert(!d.observe(true, true).newly_proved);
    const auto proved = d.observe(false, true);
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
    return 0;
}
