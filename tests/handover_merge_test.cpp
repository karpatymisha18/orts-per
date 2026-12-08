// The handover (2026-11-30): the cars a player handed over go into our
// train by their uids; their state over ours for those cars, their motion
// staying ours; only their DLLs' states.
#include <iostream>
#include <string>
#include <vector>

#include "../viewer/src/net_session.hpp"

namespace {

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        ++failures;
        std::cerr << "FAILED: " << what << '\n';
    }
}

bool has(const std::string& text, const std::string& line) { return text.find(line + '\n') != std::string::npos; }

} // namespace

int main() {
    using openrts::viewer::merge_handover;
    // Our train: our two cars (uids 10, 11), then the two taken in (12, 13).
    const std::string ours =
        "state=head 5 10 1\n"
        "state=c0.air 5\nstate=c1.air 5\nstate=c2.air 0\nstate=c3.air 0\n"
        "state=c2.motion 30 1\nstate=c3.motion 50 1\n"
        "state=condition 1 2\n"
        "state=a2.state 0\nstate=air.links 1 2 3\n"
        "state=modules 1\n"
        "state=k0.dll 1\nstate=k0.dll.valve 5\nstate=k2.dll 1\nstate=k2.dll.valve 0\n"
        "dll=0 OURS0\ndll=2 OURS2\n";
    // His train as he had it: his cars 0 and 1 are our 2 and 3 (and one we
    // do not have, uid 99).
    const std::string theirs =
        "cars=12 13 99\n"
        "state=head 9 99 0\n"
        "state=c0.air 4.8\nstate=c1.air 4.9\nstate=c2.air 3\n"
        "state=c0.motion 100 7\n"
        "state=condition 9 9\n"
        "state=a0.state 1\nstate=air.links 9 9 9\n"
        "state=modules 1\n"
        "state=k0.dll 1\nstate=k0.dll.valve 4.8\n"
        "dll=0 HIS0\ndll=1 HIS1\ndll=2 HIS2\n";
    const auto merged = merge_handover(ours, theirs, {10, 11, 12, 13});
    const auto& t = merged.text;
    check(merged.cars == 2, "two of his cars here: " + std::to_string(merged.cars));
    check(has(t, "state=head 5 10 1") && has(t, "state=condition 1 2") && has(t, "state=air.links 1 2 3") && has(t, "state=modules 1"),
          "the train's own keys stay ours");
    check(has(t, "state=c0.air 5") && has(t, "state=c1.air 5") && has(t, "state=k0.dll.valve 5"), "our cars stay ours");
    check(has(t, "state=c2.air 4.8") && has(t, "state=c3.air 4.9") && !has(t, "state=c2.air 0") && !has(t, "state=c3.air 0"),
          "his cars' air over ours, renumbered");
    check(has(t, "state=c2.motion 30 1") && has(t, "state=c3.motion 50 1") && t.find("100 7") == std::string::npos,
          "their motion stays ours");
    check(has(t, "state=a2.state 1") && !has(t, "state=a2.state 0"), "the air model's car state too");
    check(has(t, "state=k2.dll 1") && has(t, "state=k2.dll.valve 4.8") && !has(t, "state=k2.dll.valve 0"), "his module block, renumbered");
    check(has(t, "dll=2 HIS0") && has(t, "dll=3 HIS1") && t.find("OURS") == std::string::npos && t.find("HIS2") == std::string::npos,
          "only his DLLs' states, renumbered; none of a car not here");
    check(merged.dlls == 2, "two DLLs: " + std::to_string(merged.dlls));
    check(merge_handover(ours, "state=c0.air 1\n", {10}).cars == 0, "no car list: nothing of his");
    // Our cars he had taken in on his computer come as 0: not his to give.
    const auto taken = merge_handover(ours, "cars=0 0 12\nstate=c0.air 1\nstate=c1.air 1\nstate=c2.air 4\n", {10, 11, 12, 13});
    check(taken.cars == 1 && has(taken.text, "state=c0.air 5") && has(taken.text, "state=c1.air 5") && has(taken.text, "state=c2.air 4"),
          "cars he took in from us (uid 0) stay ours");
    if (failures == 0) std::cout << "handover merge: all checks passed\n";
    return failures == 0 ? 0 : 1;
}
