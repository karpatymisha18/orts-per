// The interlocking's commands (include/openrts/signalling/commands.hpp):
// who may, what stands against each, the two steps of a responsible one, and
// what each does.

#include "model.hpp"

#include <openrts/core/hash.hpp>
#include <openrts/ui/text.hpp>

#include <algorithm>

namespace openrts::signalling {

using ui::tr;
using ui::trf;

namespace {

template <class... Ts> struct overloaded : Ts... {
    using Ts::operator()...;
};
template <class... Ts> overloaded(Ts...) -> overloaded<Ts...>;

Reason reason(ReasonCode code, ObjectRef subject = {}, ObjectRef by = {}, bool waits = false, std::int64_t eta = -1) {
    return Reason{code, subject, by, eta, waits};
}

// A command off a wire may name nothing: a station, a switch the line has not. It is refused,
// and the refusal is still put into words; "?" stands where a name would.
template <class Id, class Items> [[nodiscard]] bool known(const Id id, const Items& items) {
    return id != Id::none && ix(id) < items.size();
}

std::string names(const std::vector<SectionId>& sections, const Infrastructure& in) {
    std::string text;
    for (const auto s : sections) {
        if (!text.empty()) text += ", ";
        text += known(s, in.sections) ? in.at(s).name : std::string("?");
    }
    return text;
}

} // namespace

bool responsible(const CommandBody& body) {
    return std::visit(overloaded{[](const ArtificialRelease&) { return true; }, [](const ThrowSwitch& c) { return c.auxiliary; },
                                 [](const Invitation& c) { return !c.held; }, [](const CloseTrack& c) { return !c.closed; },
                                 [](const ShuntBeyond&) { return true; }, [](const NabArrival& c) { return c.artificial; }, [](const auto&) { return false; }},
                      body);
}

BeyondKind beyond_kind(const Infrastructure& in, const State& state, const SignalId entry) {
    if (entry == SignalId::none || ix(entry) >= in.signals.size()) return BeyondKind::staff;
    const auto& signal = in.at(entry);
    if (signal.behind == SectionId::none || in.at(signal.behind).stretch == StretchId::none) return BeyondKind::staff;
    const auto& section = in.at(signal.behind);
    const auto& stretch = in.at(section.stretch);
    if (stretch.tracks.size() < 2 || section.stretch_track >= stretch.tracks.size()) return BeyondKind::staff;
    const auto& track = stretch.tracks[section.stretch_track];
    // The entry signal faces the trains that come in: the move goes out the other way. The right track is the one
    // that runs that way by default, and it is the right one only while it runs so.
    const int out = -signal.dir;
    if (track.normal_dir == out && state.stretches[ix(section.stretch)][section.stretch_track].dir == out) return BeyondKind::verbal;
    return track.one_way ? BeyondKind::phone : BeyondKind::staff;
}

StationId beyond_neighbour(const Infrastructure& in, const SignalId entry) {
    if (entry == SignalId::none || ix(entry) >= in.signals.size()) return StationId::none;
    const auto& signal = in.at(entry);
    if (signal.behind == SectionId::none || in.at(signal.behind).stretch == StretchId::none) return StationId::none;
    const auto& stretch = in.at(in.at(signal.behind).stretch);
    return stretch.a == signal.station ? stretch.b : stretch.a;
}

bool responsible(const CommandBody& body, const Infrastructure& in, const State& state) {
    if (const auto* out = std::get_if<ShuntBeyond>(&body)) return beyond_kind(in, state, out->entry) != BeyondKind::verbal;
    return responsible(body);
}

std::uint64_t body_hash(const CommandBody& body, const Infrastructure&) {
    core::HashBuilder h;
    h.add(static_cast<std::uint64_t>(body.index()));
    std::visit(overloaded{[&](const ArtificialRelease& c) {
                              for (const auto s : c.sections) h.add(static_cast<std::uint64_t>(ix(s)));
                          },
                          [&](const ThrowSwitch& c) {
                              h.add(static_cast<std::uint64_t>(ix(c.sw)));
                              h.add(static_cast<std::uint64_t>(c.minus ? 1 : 0));
                          },
                          [&](const Invitation& c) {
                              h.add(static_cast<std::uint64_t>(ix(c.signal)));
                              h.add(static_cast<std::uint64_t>(ix(c.end.signal)));
                              h.add(static_cast<std::uint64_t>(ix(c.end.section)));
                          },
                          [&](const CloseTrack& c) { h.add(static_cast<std::uint64_t>(ix(c.section))); },
                          [&](const ShuntBeyond& c) {
                              h.add(static_cast<std::uint64_t>(ix(c.start)));
                              h.add(static_cast<std::uint64_t>(ix(c.entry)));
                          },
                          [&](const NabArrival& c) {
                               h.add(static_cast<std::uint64_t>(ix(c.entry)));
                               h.add(static_cast<std::uint64_t>(c.artificial ? 1 : 0));
                           },
                           [&](const NabControl& c) {
                               h.add(static_cast<std::uint64_t>(ix(c.stretch)));
                               h.add(static_cast<std::uint64_t>(c.track));
                               h.add(static_cast<std::uint64_t>(ix(c.station)));
                               h.add(static_cast<std::uint64_t>(c.action));
                           },
                           [](const auto&) {}},
               body);
    return h.digest()[0];
}

std::string describe(const CommandBody& body, const Infrastructure& in, const State& st) {
    const auto route_name = [&](SignalId start, const RouteEnd& end, RouteKind kind) {
        for (const auto& r : in.routes)
            if (r.start == start && r.kind == kind && !r.beyond_entry &&
                ((end.signal != SignalId::none && (r.end_signal == end.signal || r.next_signal == end.signal)) ||
                 (end.section != SectionId::none && !r.behind_signal && (r.destination == end.section || r.beyond == end.section))))
                return r.name;
        std::string to = known(end.signal, in.signals) ? in.at(end.signal).name : known(end.section, in.sections) ? in.at(end.section).name : "?";
        return (known(start, in.signals) ? in.at(start).name : std::string("?")) + " → " + to;
    };
    const auto station_name = [&](StationId id) { return known(id, in.stations) ? in.at(id).name : std::string("?"); };
    const auto instance_name = [&](RouteInstanceId id) {
        const auto* inst = st.instance(id);
        return inst ? in.at(inst->route).name : std::string(tr("(ended)"));
    };
    return std::visit(
        overloaded{
            [&](const SetRoute& c) {
                const bool own = c.route != RouteId::none && ix(c.route) < in.routes.size();
                const auto name = own ? in.at(c.route).name : route_name(c.start, c.end, c.kind);
                return c.kind == RouteKind::shunting ? trf("Shunting route %s", name.c_str()) : trf("Route %s", name.c_str());
            },
            [&](const CancelRoute& c) { return trf("Cancel of route %s", instance_name(c.instance).c_str()); },
            [&](const ArtificialRelease& c) { return trf("Artificial release of %s", names(c.sections, in).c_str()); },
            [&](const ThrowSwitch& c) {
                const auto number = known(c.sw, in.switches) ? in.at(c.sw).number : std::string("?");
                return c.auxiliary ? trf("Auxiliary throw of switch %s to %s", number.c_str(), c.minus ? tr("minus") : tr("plus"))
                                   : trf("Throw of switch %s to %s", number.c_str(), c.minus ? tr("minus") : tr("plus"));
            },
            [&](const Block& c) {
                const auto name = name_of(c.object, in, &st);
                return c.on ? trf("Blocking of %s", name.c_str()) : trf("Unblocking of %s", name.c_str());
            },
            [&](const Invitation& c) { return trf("Invitation %s", route_name(c.signal, c.end, RouteKind::train).c_str()); },
            [&](const ChangeDirection& c) { return trf("Change of direction: %s", name_of(ref(c.stretch, c.track), in, &st).c_str()); },
            [&](const ForceChangeDirection& c) { return trf("Forced change of direction: %s", name_of(ref(c.stretch, c.track), in, &st).c_str()); },
            [&](const GiveConsent& c) {
                const auto name = name_of(ref(c.stretch, c.track), in, &st);
                return c.on ? trf("Consent to the change of direction: %s", name.c_str()) : trf("Consent refused: %s", name.c_str());
            },
            [&](const CloseTrack& c) {
                std::string name = "?";
                if (known(c.section, in.sections)) {
                    const auto& s = in.at(c.section);
                    name = s.track.empty() ? s.name : s.track;
                }
                return c.closed ? trf("Closing of track %s", name.c_str()) : trf("Opening of track %s", name.c_str());
            },
            [&](const SetAutoWorking& c) {
                return c.on ? trf("Auto working on: %s", instance_name(c.instance).c_str()) : trf("Auto working off: %s", instance_name(c.instance).c_str());
            },
            [&](const Handover& c) {
                const auto name = station_name(c.station);
                return c.to_role == Role::dsp ? trf("Directive: station %s goes to the DSP", name.c_str())
                                              : trf("Directive: station %s goes to central control", name.c_str());
            },
            [&](const RequestControl& c) {
                const auto name = station_name(c.station);
                return c.on ? trf("Request for control of station %s", name.c_str()) : trf("The request for station %s is declined", name.c_str());
            },
            [&](const AcceptControl& c) {
                const auto name = station_name(c.station);
                return c.accept ? trf("Acceptance of the directive for station %s", name.c_str())
                                : trf("Refusal of the directive for station %s", name.c_str());
            },
            [&](const Reopen& c) { return trf("Reopening of signal %s", known(c.signal, in.signals) ? in.at(c.signal).name.c_str() : "?"); },
            [&](const ShuntBeyond& c) {
                return trf("Shunting beyond entry signal %s from %s", known(c.entry, in.signals) ? in.at(c.entry).name.c_str() : "?",
                           known(c.start, in.signals) ? in.at(c.start).name.c_str() : "?");
            },
            [&](const ConsentBeyond& c) {
                const auto* inst = st.instance(c.instance);
                const auto name = inst && in.at(inst->route).end_signal != SignalId::none ? in.at(in.at(inst->route).end_signal).name : std::string("?");
                return c.on ? trf("Consent to shunting beyond entry signal %s", name.c_str())
                            : trf("Consent refused: shunting beyond entry signal %s", name.c_str());
            },
            [&](const NabArrival& c) {
                const auto name = known(c.entry, in.signals) ? in.at(c.entry).name : std::string("?");
                return c.artificial ? trf("Artificial НАБ arrival proving at %s", name.c_str())
                                    : trf("Arrival block signal from %s", name.c_str());
            },
            [&](const NabControl& c) {
                static const char* actions[] = {"give consent", "cancel consent", "call neighbour", "cancel call", "auxiliary ВК"};
                const auto action = c.action < 5 ? actions[c.action] : "unknown НАБ control";
                const auto name = known(c.station, in.stations) ? in.at(c.station).name : std::string("?");
                return trf("НАБ %s: %s", action, name.c_str());
            },
        },
        body);
}

const Route* World::Impl::find_route(SignalId start, const RouteEnd& end, RouteKind kind) const {
    return in.find_route(start, end.signal, end.section, kind);
}

const Route* World::Impl::find_route(const SetRoute& c) const {
    if (c.route == RouteId::none) return find_route(c.start, c.end, c.kind);
    if (ix(c.route) >= in.table_routes()) return nullptr;
    const auto& r = in.at(c.route);
    return r.start == c.start && r.kind == c.kind ? &r : nullptr;
}

void World::Impl::check(const Route& r, bool invitation, RouteInstanceId self, std::vector<Reason>& reasons) const {
    const auto route_of = [&](RouteInstanceId id) {
        const auto* inst = st.instance(id);
        return inst ? ref(inst->route) : ObjectRef{};
    };
    if (st.signals[ix(r.start)].blocked) reasons.push_back(reason(ReasonCode::signal_blocked, ref(r.start)));
    if (const auto* other = st.from_signal(in, r.start); other && other->id != self) {
        // Nothing else matters: its sections are that route's own.
        reasons.push_back(reason(ReasonCode::route_already_set, ref(other->route), ref(r.start)));
        return;
    }
    for (std::size_t i = 0; i < r.sections.size(); ++i) {
        const auto sec = r.sections[i];
        const auto& s = st.sections[ix(sec)];
        if (s.locked_by != RouteInstanceId::none && s.locked_by != self)
            reasons.push_back(reason(ReasonCode::section_locked, ref(sec), route_of(s.locked_by), true));
        if (s.blocked) reasons.push_back(reason(ReasonCode::section_blocked, ref(sec)));
        if (s.closed && r.kind == RouteKind::train) reasons.push_back(reason(ReasonCode::track_closed, ref(sec)));
        // A train route: free to its end; a shunting one: its first section; an invitation: as it is.
        if (!invitation && (r.kind == RouteKind::train || i == 0) && s.occupancy != Occupancy::free)
            reasons.push_back(reason(ReasonCode::section_occupied, ref(sec), {}, true));
    }
    // A route onto the same track from the other end, a reception onto the track a shunting move leads to.
    if (r.destination != SectionId::none) {
        if (!r.track_end) {
            const auto& d = st.sections[ix(r.destination)];
            if (d.locked_by != RouteInstanceId::none && d.locked_by != self)
                reasons.push_back(reason(ReasonCode::conflicting_route, route_of(d.locked_by), {}, true));
        }
        for (const auto& other : st.routes) {
            if (other.id == self || other.phase == Phase::waiting) continue;
            const auto& o = in.at(other.route);
            if (o.destination == r.destination && o.dir != r.dir && st.sections[ix(r.destination)].locked_by != other.id)
                reasons.push_back(reason(ReasonCode::conflicting_route, ref(other.route), {}, true));
        }
    }
    for (const auto& w : r.switches) {
        const auto& s = st.switches[ix(w.sw)];
        const auto& def = in.at(w.sw);
        if (s.locked_by != RouteInstanceId::none && s.locked_by != self && s.minus != w.minus) {
            reasons.push_back(reason(ReasonCode::switch_locked, ref(w.sw), route_of(s.locked_by), true));
            continue;
        }
        if (s.position == Position::lost) {
            reasons.push_back(reason(ReasonCode::switch_no_control, ref(w.sw)));
            continue;
        }
        if (s.minus == w.minus) continue; // there, or going there
        // The crossover's other switch locked the other way holds this one too.
        if (def.pair != SwitchId::none) {
            const auto& p = st.switches[ix(def.pair)];
            if (p.locked_by != RouteInstanceId::none && p.locked_by != self && p.minus != w.minus) {
                reasons.push_back(reason(ReasonCode::switch_locked, ref(def.pair), route_of(p.locked_by), true));
                continue;
            }
        }
        if (s.blocked) reasons.push_back(reason(ReasonCode::switch_blocked, ref(w.sw)));
        else if (s.local) reasons.push_back(reason(ReasonCode::switch_local, ref(w.sw)));
        else if (occupied(def.section)) reasons.push_back(reason(ReasonCode::switch_occupied, ref(w.sw), ref(def.section), !invitation));
    }
    if (&r >= in.routes.data() && &r < in.routes.data() + in.routes.size())
        crossing_obstacles(r, static_cast<RouteId>(&r - in.routes.data()), invitation, self, reasons);
    if (r.cls == RouteClass::departure && r.stretch != StretchId::none) {
        const auto& t = st.stretches[ix(r.stretch)][r.stretch_track];
        if (t.changing_until != 0) reasons.push_back(reason(ReasonCode::stretch_changing, ref(r.stretch, r.stretch_track), {}, true));
        else {
            const auto& track = in.at(r.stretch).tracks[r.stretch_track];
            // On НАБ, the receiving station's consent authorizes a departure in that
            // direction even when the remembered stretch direction still points the
            // other way. АБ and ordinary double-track direction checks stay unchanged.
            const bool nab_consent = track.block_system == StretchBlockSystem::semi_automatic &&
                                     (r.dir > 0 ? t.nab_consent_a_to_b : t.nab_consent_b_to_a);
            if (t.dir != r.dir && !nab_consent)
                reasons.push_back(reason(ReasonCode::stretch_direction, ref(r.stretch, r.stretch_track), {}, true));
        }
        // A shunting move is let out onto that track past an entry signal: no train goes there.
        if (const auto* out = beyond_over(r.stretch, r.stretch_track, self))
            reasons.push_back(reason(ReasonCode::beyond_permitted, ref(in.at(out->route).end_signal), {}, true));
        // The first block section past the exit signal is the departure's own condition (rules 10; the
        // dispatchers among the testers: with it occupied the route «не должен замыкаться»): before, the
        // route was locked and its signal waited closed. An invitation is given as it is.
        if (!invitation && r.kind == RouteKind::train && r.beyond != SectionId::none && occupied(r.beyond))
            reasons.push_back(reason(ReasonCode::block_occupied, ref(r.beyond), {}, true));
    }
}

// A diamond crossing (Infrastructure::crossings) is one route's at a time: a route over its other
// side that still locks its section there is a conflicting one, as one onto the same track from the
// other end is; a train on the other side holds it as a train on a section of the route would.
void World::Impl::crossing_obstacles(const Route& r, const RouteId id, const bool invitation, const RouteInstanceId self,
                                     std::vector<Reason>& reasons) const {
    const auto mine = in.crossings_of(id);
    if (mine.empty()) return;
    for (const auto& other : st.routes) {
        if (other.id == self || other.phase == Phase::waiting) continue;
        bool against = false;
        for (const auto& p : mine)
            for (const auto& q : in.crossings_of(other.route))
                if (q.crossing == p.crossing && q.side != p.side)
                    for (const auto sec : q.sections) against = against || st.sections[ix(sec)].locked_by == other.id;
        if (against) reasons.push_back(reason(ReasonCode::conflicting_route, ref(other.route), {}, true));
    }
    if (invitation) return;
    if (const auto sec = crossing_train(r, id); sec != SectionId::none) reasons.push_back(reason(ReasonCode::section_occupied, ref(sec), {}, true));
}

SectionId World::Impl::crossing_train(const Route&, const RouteId id) const {
    for (const auto& p : in.crossings_of(id)) {
        const auto at = static_cast<std::size_t>(p.crossing) * 2 + (p.side == 0 ? 1 : 0);
        if (at < crossing_busy.size() && crossing_busy[at] != SectionId::none) return crossing_busy[at];
    }
    return SectionId::none;
}

SectionId World::Impl::past(SignalId entry) const {
    return entry == SignalId::none ? SectionId::none : in.at(entry).behind;
}

const RouteInstance* World::Impl::beyond_over(StretchId stretch, std::uint8_t track, RouteInstanceId but) const {
    if (stretch == StretchId::none) return nullptr;
    for (const auto& inst : st.routes) {
        if (inst.id == but || inst.phase == Phase::waiting) continue;
        const auto& r = in.at(inst.route);
        if (!r.beyond_entry) continue;
        const auto sec = past(r.end_signal);
        if (sec != SectionId::none && in.at(sec).stretch == stretch && in.at(sec).stretch_track == track) return &inst;
    }
    return nullptr;
}

void World::Impl::beyond_obstacles(const Route& r, RouteInstanceId self, std::vector<Reason>& reasons) const {
    // One permission past an entry signal at a time.
    for (const auto& other : st.routes)
        if (other.id != self && in.at(other.route).beyond_entry && in.at(other.route).end_signal == r.end_signal &&
            (other.phase != Phase::waiting || other.consent_wanted)) {
            reasons.push_back(reason(other.phase == Phase::waiting ? ReasonCode::route_already_queued : ReasonCode::beyond_permitted,
                                     other.phase == Phase::waiting ? ref(other.route) : ref(r.end_signal)));
            return;
        }
    check(r, false, self, reasons);
    const auto sec = past(r.end_signal);
    if (sec == SectionId::none) return;
    if (occupied(sec)) reasons.push_back(reason(ReasonCode::block_occupied, ref(sec)));
    const auto& section = in.at(sec);
    if (section.stretch == StretchId::none) return;
    const auto subject = ref(section.stretch, section.stretch_track);
    const auto& t = st.stretches[ix(section.stretch)][section.stretch_track];
    if (t.changing_until != 0 || t.asked != 0) reasons.push_back(reason(ReasonCode::stretch_changing, subject));
    // The key-staff is withdrawn while the whole track of the stretch is free.
    if (beyond_kind(in, st, r.end_signal) == BeyondKind::staff && !occupied(sec))
        for (const auto other : in.at(section.stretch).tracks[section.stretch_track].sections)
            if (occupied(other)) {
                reasons.push_back(reason(ReasonCode::block_occupied, ref(other)));
                break;
            }
    // A train let onto that track, from either end.
    for (const auto& inst : st.routes) {
        const auto& o = in.at(inst.route);
        if (inst.phase == Phase::waiting || o.cls != RouteClass::departure || o.stretch != section.stretch || o.stretch_track != section.stretch_track)
            continue;
        if (yields(inst)) continue; // an auto-working one no train has come to: it is cancelled as the move is let out
        reasons.push_back(reason(ReasonCode::stretch_departure, subject, ref(inst.route)));
        break;
    }
}

// The consents a move out past an entry signal waits for (RouteInstance::consent_missing); who is not there, the
// server answers for, and the journal says so.
std::uint8_t World::Impl::beyond_consents(const Route& r, const Actor& actor) {
    if (!settings.beyond_consent || actor.role == Role::admin || actor.role == Role::server) return 0;
    std::uint8_t missing = 0;
    const auto& entry = in.at(r.end_signal).name;
    if (actor.role != Role::dnc) {
        if (st.stations[ix(r.station)].dnc) missing |= 1;
        else say(JournalKind::event, r.station, trf("No DNC on the line: the server consents to shunting beyond entry signal %s itself", entry.c_str()));
    }
    const auto neighbour = beyond_neighbour(in, r.end_signal);
    if (neighbour == StationId::none) {
        say(JournalKind::event, r.station,
            trf("The stretch behind entry signal %s leads off the line: the server consents for the neighbouring station", entry.c_str()));
        return missing;
    }
    const auto& there = st.stations[ix(neighbour)];
    const auto& name = in.at(neighbour).name;
    if (there.control == Control::dsp) {
        missing |= 2;
    } else if (there.control == Control::dc && there.dnc) {
        // The ДНЦ sets its routes: his consent is that station's as well.
        if (actor.role != Role::dnc) missing |= 1;
        say(JournalKind::event, r.station,
            trf("Station %s is under the DNC's control: his consent to shunting beyond entry signal %s is that station's too", name.c_str(), entry.c_str()));
    } else {
        say(JournalKind::event, r.station,
            trf("Nobody holds station %s: the server consents for it to shunting beyond entry signal %s", name.c_str(), entry.c_str()));
    }
    return missing;
}

// Which of the consents an instance waits for this actor may give.
std::uint8_t World::Impl::consent_of(const RouteInstance& inst, const Actor& actor) const {
    if (actor.role == Role::admin || actor.role == Role::server) return inst.consent_missing;
    const auto& r = in.at(inst.route);
    const auto neighbour = beyond_neighbour(in, r.end_signal);
    std::uint8_t bits = 0;
    if (actor.role == Role::dnc && (actor.answers_for(r.station) || (neighbour != StationId::none && actor.answers_for(neighbour)))) bits |= 1;
    if (actor.role == Role::dsp && neighbour != StationId::none && controls(actor, neighbour)) bits |= 2;
    return static_cast<std::uint8_t>(bits & inst.consent_missing);
}

void World::Impl::permit_beyond(RouteInstance& instance) {
    const auto id = instance.id;
    // The auto-working departures onto that track give way, as to a change of its direction
    // (collected first: a cancel may take an instance out of the list).
    if (const auto sec = past(in.at(instance.route).end_signal); sec != SectionId::none && in.at(sec).stretch != StretchId::none) {
        std::vector<RouteInstanceId> giving_way;
        for (const auto& other : st.routes) {
            const auto& o = in.at(other.route);
            if (other.phase != Phase::waiting && o.cls == RouteClass::departure && o.stretch == in.at(sec).stretch &&
                o.stretch_track == in.at(sec).stretch_track && yields(other))
                giving_way.push_back(other.id);
        }
        for (const auto other : giving_way)
            if (auto* o = st.instance(other)) cancel(*o, nullptr);
    }
    auto& inst = *st.instance(id);
    inst.consent_wanted = false;
    inst.consent_missing = 0;
    inst.permitted_at = st.tick;
    {
        const auto& r = in.at(inst.route);
        if (const auto sec = past(r.end_signal); sec != SectionId::none && in.at(sec).stretch != StretchId::none &&
                                                 beyond_kind(in, st, r.end_signal) == BeyondKind::staff)
            say(JournalKind::event, r.station,
                trf("The key-staff of %s is withdrawn and handed to the driver of the move: the stretch is locked from both ends until it is put back",
                    name_of(ref(in.at(sec).stretch, in.at(sec).stretch_track), in, &st).c_str()));
    }
    lock(inst);
}

RouteInstanceId World::Impl::create(RouteId route, const Actor& by, std::uint64_t command, RouteInstanceId series, Phase phase) {
    RouteInstance inst;
    inst.id = static_cast<RouteInstanceId>(next_instance++);
    inst.route = route;
    inst.series = series == RouteInstanceId::none ? inst.id : series;
    inst.by = by;
    inst.command = command;
    inst.phase = phase;
    inst.progress.assign(in.at(route).sections.size(), 0);
    st.routes.push_back(std::move(inst));
    log.routes.push_back(st.routes.back().id);
    return st.routes.back().id;
}

void World::Impl::lock(RouteInstance& inst) {
    const auto& r = in.at(inst.route);
    for (const auto sec : r.sections) {
        st.sections[ix(sec)].locked_by = inst.id;
        touch(sec);
    }
    // The section a shunting route leads onto is locked with it (rules 9), an occupied one too (rules
    // 10): a move is sent onto an occupied track, and nothing else is set onto that track meanwhile.
    if (r.locks_destination()) {
        auto& t = st.sections[ix(r.destination)];
        if (t.locked_by == RouteInstanceId::none) {
            t.locked_by = inst.id;
            touch(r.destination);
        }
    }
    std::string thrown;
    for (const auto& w : r.switches) {
        auto& s = st.switches[ix(w.sw)];
        if (!w.flank) {
            s.locked_by = inst.id;
            touch(w.sw);
        }
        if (s.minus != w.minus) {
            start_throw(w.sw, w.minus);
            if (!thrown.empty()) thrown += ", ";
            thrown += in.at(w.sw).number;
        }
    }
    inst.phase = Phase::throwing;
    inst.why = {};
    touch(inst);
    if (thrown.empty()) say(JournalKind::event, r.station, trf("Route %s is locked", r.name.c_str()), &inst.by);
    else say(JournalKind::event, r.station, trf("Route %s is locked; switches thrown: %s", r.name.c_str(), thrown.c_str()), &inst.by);
}

void World::Impl::retry_waiting() {
    for (std::size_t i = 0; i < st.routes.size(); ++i) {
        if (st.routes[i].phase != Phase::waiting || st.routes[i].consent_wanted) continue;
        std::vector<Reason> reasons;
        const auto& r = in.at(st.routes[i].route);
        check(r, false, st.routes[i].id, reasons);
        auto& inst = st.routes[i];
        if (reasons.empty()) {
            lock(inst);
        } else if (!(inst.why == reasons.front())) {
            inst.why = reasons.front();
            touch(inst);
        }
    }
}

// A command from a console: a ДСП's, a ДНЦ's.
bool World::Impl::by_hand(const Actor& actor) {
    return actor.role == Role::dsp || actor.role == Role::dnc;
}

bool World::Impl::controls(const Actor& actor, StationId station) const {
    if (actor.role == Role::admin || actor.role == Role::server) return true;
    if (station == StationId::none) return false;
    const auto& s = st.stations[ix(station)];
    switch (s.control) {
    case Control::dsp: return actor.role == Role::dsp && actor.user == s.user && actor.answers_for(station);
    case Control::dc: return actor.role == Role::dnc && actor.answers_for(station);
    case Control::nobody: return actor.role == Role::automation;
    }
    return false;
}

// The station whose controller may give the command.
StationId World::Impl::station_of(const CommandBody& body) const {
    const auto of_instance = [&](RouteInstanceId id) {
        const auto* inst = st.instance(id);
        return inst ? in.at(inst->route).station : StationId::none;
    };
    const auto sender_after = [&](StretchId id, std::uint8_t track, bool asked) {
        if (id == StretchId::none || ix(id) >= in.stretches.size() || track >= in.stretches[ix(id)].tracks.size()) return StationId::none;
        const auto& t = st.stretches[ix(id)][track];
        // The station that sends once the direction is the other one.
        const int after = asked && t.asked != 0 ? t.asked : -t.dir;
        return after > 0 ? in.at(id).a : in.at(id).b;
    };
    return std::visit(
        overloaded{
            [&](const SetRoute& c) { return known(c.start, in.signals) ? in.at(c.start).station : StationId::none; },
            [&](const CancelRoute& c) { return of_instance(c.instance); },
            [&](const ArtificialRelease& c) {
                return !c.sections.empty() && known(c.sections.front(), in.sections) ? in.at(c.sections.front()).station : StationId::none;
            },
            [&](const ThrowSwitch& c) { return known(c.sw, in.switches) ? in.at(c.sw).station : StationId::none; },
            [&](const Block& c) {
                switch (c.object.kind) {
                case ObjectRef::section: return c.object.id < in.sections.size() ? in.sections[c.object.id].station : StationId::none;
                case ObjectRef::sw: return c.object.id < in.switches.size() ? in.switches[c.object.id].station : StationId::none;
                case ObjectRef::signal: return c.object.id < in.signals.size() ? in.signals[c.object.id].station : StationId::none;
                default: return StationId::none;
                }
            },
            [&](const Invitation& c) { return known(c.signal, in.signals) ? in.at(c.signal).station : StationId::none; },
            [&](const ChangeDirection& c) { return sender_after(c.stretch, c.track, false); },
            [&](const ForceChangeDirection& c) { return sender_after(c.stretch, c.track, false); },
            [&](const GiveConsent& c) {
                // The other end: the station that sends now and will receive.
                const auto sender = sender_after(c.stretch, c.track, true);
                if (c.stretch == StretchId::none || ix(c.stretch) >= in.stretches.size()) return StationId::none;
                return sender == in.at(c.stretch).a ? in.at(c.stretch).b : in.at(c.stretch).a;
            },
            [&](const CloseTrack& c) { return known(c.section, in.sections) ? in.at(c.section).station : StationId::none; },
            [&](const SetAutoWorking& c) { return of_instance(c.instance); },
            [&](const Handover& c) { return known(c.station, in.stations) ? c.station : StationId::none; },
            [&](const RequestControl& c) { return known(c.station, in.stations) ? c.station : StationId::none; },
            [&](const AcceptControl& c) { return known(c.station, in.stations) ? c.station : StationId::none; },
            [&](const Reopen& c) { return known(c.signal, in.signals) ? in.at(c.signal).station : StationId::none; },
            [&](const ShuntBeyond& c) { return known(c.start, in.signals) ? in.at(c.start).station : StationId::none; },
            [&](const ConsentBeyond& c) { return of_instance(c.instance); },
            [&](const NabArrival& c) { return known(c.entry, in.signals) ? in.at(c.entry).station : StationId::none; },
            [&](const NabControl& c) { return c.station; },
        },
        body);
}

std::uint32_t World::Impl::rev_of(const ObjectRef& object) const {
    switch (object.kind) {
    case ObjectRef::section: return st.sections[object.id].rev;
    case ObjectRef::sw: return st.switches[object.id].rev;
    case ObjectRef::signal: return st.signals[object.id].rev;
    default: return 0;
    }
}

void World::Impl::touched(const CommandBody& body, std::vector<std::pair<ObjectRef, std::uint32_t>>& revs) const {
    std::vector<ObjectRef> objects;
    std::visit(overloaded{[&](const ArtificialRelease& c) {
                              for (const auto s : c.sections) objects.push_back(ref(s));
                          },
                          [&](const ThrowSwitch& c) {
                              objects.push_back(ref(c.sw));
                              objects.push_back(ref(in.at(c.sw).section));
                          },
                          [&](const Invitation& c) {
                              objects.push_back(ref(c.signal));
                              if (const auto* r = find_route(c.signal, c.end, RouteKind::train)) {
                                  for (const auto s : r->sections) objects.push_back(ref(s));
                                  for (const auto& w : r->switches) objects.push_back(ref(w.sw));
                              }
                          },
                          [&](const CloseTrack& c) { objects.push_back(ref(c.section)); },
                          [&](const ShuntBeyond& c) {
                              if (const auto* r = in.beyond_route(c.start, c.entry)) {
                                  objects.push_back(ref(c.start));
                                  for (const auto s : r->sections) objects.push_back(ref(s));
                                  for (const auto& w : r->switches) objects.push_back(ref(w.sw));
                                  if (const auto sec = past(c.entry); sec != SectionId::none) objects.push_back(ref(sec));
                              }
                          },
                          [&](const NabArrival& c) { objects.push_back(ref(c.entry)); },
                           [](const auto&) {}},
               body);
    for (const auto& o : objects) revs.emplace_back(o, rev_of(o));
}

void World::Impl::conditions(const Command& command, std::vector<Reason>& reasons, std::vector<Reason>& effects) const {
    const auto valid = [&](StationId id) { return id != StationId::none && ix(id) < in.stations.size(); };
    std::visit(
        overloaded{
            [&](const SetRoute& c) {
                const auto* r = find_route(c);
                if (!r) {
                    reasons.push_back(reason(ReasonCode::no_path, c.start == SignalId::none ? ObjectRef{} : ref(c.start),
                                             c.end.signal != SignalId::none ? ref(c.end.signal)
                                             : c.end.section != SectionId::none ? ref(c.end.section) : ObjectRef{}));
                    return;
                }
                // The same route asked again while its instance waits in the queue (rules 3; the testers,
                // 2026-12-18: a route given twice stood in the queue twice, and when the train had left by
                // the first the second locked and opened the signal for nobody, holding the throat). One
                // that is set already is check()'s to say; the next instance of auto working is made by
                // the world itself, not by a command.
                const auto route = static_cast<RouteId>(r - in.routes.data());
                for (const auto& other : st.routes)
                    if (other.route == route && other.phase == Phase::waiting) {
                        reasons.push_back(reason(ReasonCode::route_already_queued, ref(route)));
                        return;
                    }
                check(*r, false, RouteInstanceId::none, reasons);
                if (r->cls == RouteClass::departure && r->stretch != StretchId::none &&
                    ix(r->stretch) < in.stretches.size() && r->stretch_track < in.at(r->stretch).tracks.size() &&
                    in.at(r->stretch).tracks[r->stretch_track].block_system == StretchBlockSystem::semi_automatic) {
                    const auto& nab = st.stretches[ix(r->stretch)][r->stretch_track];
                    const bool consent = r->dir > 0 ? nab.nab_consent_a_to_b : nab.nab_consent_b_to_a;
                    if (!consent) reasons.push_back(reason(ReasonCode::nab_consent_missing, ref(r->stretch, r->stretch_track)));
                }
            },
            [&](const CancelRoute& c) {
                const auto* inst = st.instance(c.instance);
                if (!inst) reasons.push_back(reason(ReasonCode::route_ended));
                else if (inst->phase == Phase::cancelling) reasons.push_back(reason(ReasonCode::already_so));
                else if (inst->phase == Phase::beyond) {
                    // The permission is given back once the move is inside again: nothing past the entry
                    // signal, nothing on the track before it.
                    const auto& r = in.at(inst->route);
                    for (const auto sec : {past(r.end_signal), r.destination})
                        if (sec != SectionId::none && occupied(sec)) {
                            reasons.push_back(reason(ReasonCode::beyond_not_back, ref(r.end_signal), ref(sec)));
                            break;
                        }
                } else if (!inst->invitation && !inst->progress.empty() && inst->progress[0] != 0)
                    reasons.push_back(reason(ReasonCode::route_in_use, ref(inst->route)));
            },
            [&](const ArtificialRelease& c) {
                if (c.sections.empty()) reasons.push_back(reason(ReasonCode::not_locked));
                for (const auto sec : c.sections) {
                    if (sec == SectionId::none || ix(sec) >= st.sections.size()) {
                        reasons.push_back(reason(ReasonCode::not_locked));
                        continue;
                    }
                    const auto& s = st.sections[ix(sec)];
                    if (s.locked_by == RouteInstanceId::none) reasons.push_back(reason(ReasonCode::not_locked, ref(sec)));
                    else if (s.release_at != 0) reasons.push_back(reason(ReasonCode::release_running, ref(sec)));
                    else {
                        const auto* inst = st.instance(s.locked_by);
                        const bool train = !inst || in.at(inst->route).kind == RouteKind::train;
                        effects.push_back(reason(ReasonCode::will_release, ref(sec), {}, false,
                                                 train ? settings.release_train : settings.release_shunting));
                    }
                }
            },
            [&](const ThrowSwitch& c) {
                if (c.sw == SwitchId::none || ix(c.sw) >= st.switches.size()) {
                    reasons.push_back(reason(ReasonCode::not_built));
                    return;
                }
                bool under_train = false;
                const auto one = [&](SwitchId id) {
                    const auto& s = st.switches[ix(id)];
                    const auto& def = in.at(id);
                    if (s.locked_by != RouteInstanceId::none) {
                        const auto* inst = st.instance(s.locked_by);
                        reasons.push_back(reason(ReasonCode::switch_locked, ref(id), inst ? ref(inst->route) : ObjectRef{}));
                    } else if (s.position == Position::lost) reasons.push_back(reason(ReasonCode::switch_no_control, ref(id)));
                    else if (s.blocked) reasons.push_back(reason(ReasonCode::switch_blocked, ref(id)));
                    else if (s.local) reasons.push_back(reason(ReasonCode::switch_local, ref(id)));
                    else if (st.sections[ix(def.section)].locked_by != RouteInstanceId::none) {
                        const auto* inst = st.instance(st.sections[ix(def.section)].locked_by);
                        reasons.push_back(reason(ReasonCode::section_locked, ref(def.section), inst ? ref(inst->route) : ObjectRef{}));
                    } else if (occupied(def.section)) {
                        under_train = true;
                        if (!c.auxiliary) reasons.push_back(reason(ReasonCode::switch_occupied, ref(id), ref(def.section)));
                    }
                };
                const auto& s = st.switches[ix(c.sw)];
                if (s.minus == c.minus && s.position != Position::lost) {
                    reasons.push_back(reason(ReasonCode::already_so));
                    return;
                }
                one(c.sw);
                if (const auto pair = in.at(c.sw).pair; pair != SwitchId::none) one(pair);
                (void)under_train;
                if (c.auxiliary) effects.push_back(reason(ReasonCode::will_throw, ref(c.sw)));
            },
            [&](const Block& c) {
                bool now = false, bad = false;
                switch (c.object.kind) {
                case ObjectRef::section: bad = c.object.id >= st.sections.size(); now = !bad && st.sections[c.object.id].blocked; break;
                case ObjectRef::sw: bad = c.object.id >= st.switches.size(); now = !bad && st.switches[c.object.id].blocked; break;
                case ObjectRef::signal: bad = c.object.id >= st.signals.size(); now = !bad && st.signals[c.object.id].blocked; break;
                default: bad = true; break;
                }
                if (bad) {
                    reasons.push_back(reason(ReasonCode::not_built));
                    return;
                }
                if (now == c.on) reasons.push_back(reason(ReasonCode::already_so));
            },
            [&](const Invitation& c) {
                if (c.held) {
                    const auto* inst = c.signal == SignalId::none ? nullptr : st.from_signal(in, c.signal);
                    if (!inst || !inst->invitation) reasons.push_back(reason(ReasonCode::no_route_from, c.signal == SignalId::none ? ObjectRef{} : ref(c.signal)));
                    return;
                }
                const auto* r = find_route(c.signal, c.end, RouteKind::train);
                if (!r) {
                    reasons.push_back(reason(ReasonCode::no_path, c.signal == SignalId::none ? ObjectRef{} : ref(c.signal),
                                             c.end.signal != SignalId::none ? ref(c.end.signal)
                                             : c.end.section != SectionId::none ? ref(c.end.section) : ObjectRef{}));
                    return;
                }
                // РУ-56-2018, 3.2.4 (p. 7) and 9.2 (p. 11): no departure onto the wrong track by an invitation.
                if (wrong_way(*r)) {
                    reasons.push_back(reason(ReasonCode::invitation_wrong_track, ref(c.signal)));
                    return;
                }
                // 9.2 (p. 11): an exit signal's invitation only onto a double-track stretch with an automatic block.
                if (!invitation_out(*r)) {
                    reasons.push_back(reason(ReasonCode::invitation_no_block, ref(c.signal)));
                    return;
                }
                check(*r, true, RouteInstanceId::none, reasons);
                effects.push_back(reason(ReasonCode::will_invite, ref(c.signal)));
            },
            [&](const ChangeDirection& c) {
                if (c.stretch == StretchId::none || ix(c.stretch) >= in.stretches.size() || c.track >= in.at(c.stretch).tracks.size()) {
                    reasons.push_back(reason(ReasonCode::not_built));
                    return;
                }
                const auto& t = st.stretches[ix(c.stretch)][c.track];
                const auto subject = ref(c.stretch, c.track);
                if (in.at(c.stretch).tracks[c.track].block_system == StretchBlockSystem::semi_automatic) {
                    reasons.push_back(reason(ReasonCode::not_built, subject));
                    return;
                }
                if (in.at(c.stretch).tracks[c.track].one_way) {
                    reasons.push_back(reason(ReasonCode::stretch_one_way, subject));
                    return;
                }
                if (t.changing_until != 0) reasons.push_back(reason(ReasonCode::stretch_changing, subject));
                else if (t.asked != 0) reasons.push_back(reason(ReasonCode::already_so));
                direction_obstacles(c.stretch, c.track, reasons);
            },
            [&](const ForceChangeDirection& c) {
                if (c.stretch == StretchId::none || ix(c.stretch) >= in.stretches.size() || c.track >= in.at(c.stretch).tracks.size()) {
                    reasons.push_back(reason(ReasonCode::not_built));
                    return;
                }
                const auto& t = st.stretches[ix(c.stretch)][c.track];
                const auto subject = ref(c.stretch, c.track);
                if (in.at(c.stretch).tracks[c.track].block_system == StretchBlockSystem::semi_automatic) {
                    reasons.push_back(reason(ReasonCode::not_built, subject));
                    return;
                }
                if (in.at(c.stretch).tracks[c.track].one_way) {
                    reasons.push_back(reason(ReasonCode::stretch_one_way, subject));
                    return;
                }
                if (t.changing_until != 0) reasons.push_back(reason(ReasonCode::stretch_changing, subject));
                else if (t.asked != 0 && t.asked != -t.dir) reasons.push_back(reason(ReasonCode::already_so));
                direction_obstacles(c.stretch, c.track, reasons);
            },
            [&](const GiveConsent& c) {
                if (c.stretch == StretchId::none || ix(c.stretch) >= in.stretches.size() || c.track >= in.at(c.stretch).tracks.size()) {
                    reasons.push_back(reason(ReasonCode::not_built));
                    return;
                }
                const auto& t = st.stretches[ix(c.stretch)][c.track];
                if (in.at(c.stretch).tracks[c.track].block_system == StretchBlockSystem::semi_automatic) {
                    reasons.push_back(reason(ReasonCode::not_built, ref(c.stretch, c.track)));
                    return;
                }
                if (t.asked == 0 || t.changing_until != 0) reasons.push_back(reason(ReasonCode::already_so));
                else if (c.on) direction_obstacles(c.stretch, c.track, reasons);
            },
            [&](const CloseTrack& c) {
                if (c.section == SectionId::none || ix(c.section) >= st.sections.size() || in.at(c.section).kind != SectionKind::track) {
                    reasons.push_back(reason(ReasonCode::not_built));
                    return;
                }
                if (st.sections[ix(c.section)].closed == c.closed) reasons.push_back(reason(ReasonCode::already_so));
                else if (!c.closed) effects.push_back(reason(ReasonCode::will_open_track, ref(c.section)));
            },
            [&](const SetAutoWorking& c) {
                const auto* inst = st.instance(c.instance);
                if (!inst) reasons.push_back(reason(ReasonCode::route_ended));
                else if (in.at(inst->route).kind != RouteKind::train || inst->invitation) reasons.push_back(reason(ReasonCode::not_built));
                else if (inst->auto_working == c.on) reasons.push_back(reason(ReasonCode::already_so));
            },
            [&](const Handover& c) {
                if (!valid(c.station)) {
                    reasons.push_back(reason(ReasonCode::not_built));
                    return;
                }
                const auto& s = st.stations[ix(c.station)];
                if (c.to_role == Role::dsp ? (s.control == Control::dsp && s.user == c.to_user) : s.control == Control::dc)
                    reasons.push_back(reason(ReasonCode::already_so));
            },
            [&](const RequestControl& c) {
                if (!valid(c.station)) {
                    reasons.push_back(reason(ReasonCode::not_built));
                    return;
                }
                const auto& s = st.stations[ix(c.station)];
                if (!c.on) {
                    if (s.request_user == 0) reasons.push_back(reason(ReasonCode::already_so));
                    return;
                }
                if (s.control == Control::dsp && s.user == command.actor.user) reasons.push_back(reason(ReasonCode::already_yours, ref(c.station)));
                else if (s.request_user != 0 || s.directive) reasons.push_back(reason(ReasonCode::request_pending, ref(c.station)));
            },
            [&](const AcceptControl& c) {
                if (!valid(c.station)) {
                    reasons.push_back(reason(ReasonCode::not_built));
                    return;
                }
                const auto& s = st.stations[ix(c.station)];
                const bool mine = s.directive && command.actor.role == Role::dsp && s.directive_user == command.actor.user;
                if (!mine) reasons.push_back(reason(ReasonCode::not_addressed, ref(c.station)));
            },
            [&](const Reopen& c) {
                const auto* inst = c.signal == SignalId::none ? nullptr : st.from_signal(in, c.signal);
                if (!inst) {
                    reasons.push_back(reason(ReasonCode::no_route_from, c.signal == SignalId::none ? ObjectRef{} : ref(c.signal)));
                    return;
                }
                // A route its train never used may be opened again: nothing released, nothing occupied.
                const auto& r = in.at(inst->route);
                const bool idle = inst->phase == Phase::closed_by_train && !inst->beyond_entered &&
                                  std::none_of(inst->progress.begin(), inst->progress.end(), [](std::uint8_t p) { return p == 2; }) &&
                                  std::none_of(r.sections.begin(), r.sections.end(), [&](SectionId s) { return occupied(s); });
                if (!inst->needs_reopen && !idle) reasons.push_back(reason(ReasonCode::route_not_closed, ref(c.signal)));
            },
            [&](const ShuntBeyond& c) {
                const auto* r = known(c.start, in.signals) && known(c.entry, in.signals) ? in.beyond_route(c.start, c.entry) : nullptr;
                if (!r) {
                    reasons.push_back(reason(ReasonCode::no_path, known(c.start, in.signals) ? ref(c.start) : ObjectRef{},
                                             known(c.entry, in.signals) ? ref(c.entry) : ObjectRef{}));
                    return;
                }
                const auto kind = beyond_kind(in, st, c.entry);
                if (kind == BeyondKind::phone) {
                    reasons.push_back(reason(ReasonCode::beyond_phone));
                    return;
                }
                beyond_obstacles(*r, RouteInstanceId::none, reasons);
                const auto sec = past(c.entry);
                if (kind == BeyondKind::staff && sec != SectionId::none && in.at(sec).stretch != StretchId::none)
                    effects.push_back(reason(ReasonCode::will_take_staff, ref(in.at(sec).stretch, in.at(sec).stretch_track)));
                else effects.push_back(reason(ReasonCode::will_permit_beyond, ref(c.entry)));
            },
            [&](const ConsentBeyond& c) {
                const auto* inst = st.instance(c.instance);
                if (!inst) reasons.push_back(reason(ReasonCode::route_ended));
                else if (!inst->consent_wanted || consent_of(*inst, command.actor) == 0) reasons.push_back(reason(ReasonCode::already_so));
                else if (c.on && (inst->consent_missing & ~consent_of(*inst, command.actor)) == 0)
                    beyond_obstacles(in.at(inst->route), inst->id, reasons); // the last consent: the move is let out with it
            },
            [&](const NabArrival& c) {
                if (c.entry == SignalId::none || ix(c.entry) >= in.signals.size() ||
                    in.at(c.entry).kind != SignalKind::entry) {
                    reasons.push_back(reason(ReasonCode::not_built));
                    return;
                }
                const auto behind = in.at(c.entry).behind;
                if (behind == SectionId::none || ix(behind) >= in.sections.size()) {
                    reasons.push_back(reason(ReasonCode::not_built));
                    return;
                }
                const auto& block_section = in.at(behind);
                if (block_section.stretch == StretchId::none || ix(block_section.stretch) >= in.stretches.size() ||
                    block_section.stretch_track >= in.at(block_section.stretch).tracks.size() ||
                    in.at(block_section.stretch).tracks[block_section.stretch_track].block_system != StretchBlockSystem::semi_automatic) {
                    reasons.push_back(reason(ReasonCode::not_built));
                    return;
                }
                const auto& signal = st.signals[ix(c.entry)];
                const auto* route = st.from_signal(in, c.entry);
                const bool closed = signal.shown == Aspect::red && (!route || !route->signal_open);
                const bool invitation = signal.shown == Aspect::invitation && route && route->invitation;
                if (c.artificial ? !(closed || invitation) : !closed) {
                    reasons.push_back(reason(ReasonCode::signal_not_closed, ref(c.entry)));
                    return;
                }
                if (signal.arrival_proved && c.artificial) reasons.push_back(reason(ReasonCode::already_so));
                else if (!c.artificial && !signal.arrival_proved)
                    reasons.push_back(reason(ReasonCode::nab_not_proved));
            },
            [&](const NabControl& c) {
                if (c.stretch == StretchId::none || ix(c.stretch) >= in.stretches.size() ||
                    c.track >= in.at(c.stretch).tracks.size() || c.action > 5 ||
                    in.at(c.stretch).tracks[c.track].block_system != StretchBlockSystem::semi_automatic ||
                    (c.station != in.at(c.stretch).a && c.station != in.at(c.stretch).b)) {
                    reasons.push_back(reason(ReasonCode::not_built));
                    return;
                }
                const auto& track = st.stretches[ix(c.stretch)][c.track];
                const bool from_a = c.station == in.at(c.stretch).a;
                // Consent is given by the receiving station: A gives it for B→A.
                const bool consent = from_a ? track.nab_consent_b_to_a : track.nab_consent_a_to_b;
                const bool departed = from_a ? track.nab_departed_b_to_a : track.nab_departed_a_to_b;
                const bool opposite_consent = from_a ? track.nab_consent_a_to_b : track.nab_consent_b_to_a;
                const bool opposite_departed = from_a ? track.nab_departed_a_to_b : track.nab_departed_b_to_a;
                const bool departure_route = std::any_of(st.routes.begin(), st.routes.end(), [&](const RouteInstance& instance) {
                    const auto& route = in.at(instance.route);
                    return route.cls == RouteClass::departure && route.stretch == c.stretch &&
                           route.stretch_track == c.track && instance.phase != Phase::ended && instance.phase != Phase::refused;
                });
                const bool occupied_track = std::any_of(in.at(c.stretch).tracks[c.track].sections.begin(),
                                                        in.at(c.stretch).tracks[c.track].sections.end(),
                                                        [&](SectionId section) { return occupied(section); });
                if (c.action == 0) {
                    // Consent is exclusive in both directions. Do not overwrite an
                    // already energized opposite-direction relay: the dispatcher must
                    // cancel it through the proper procedure before requesting the other way.
                    if (consent || departed || opposite_consent || opposite_departed || departure_route || occupied_track)
                        reasons.push_back(reason(ReasonCode::stretch_departure, ref(c.stretch, c.track)));
                } else if (c.action == 1) {
                    if (!consent) reasons.push_back(reason(ReasonCode::already_so));
                    else if (departed || departure_route || occupied_track)
                        reasons.push_back(reason(ReasonCode::stretch_departure, ref(c.stretch, c.track)));
                } else if (c.action == 2) {
                    if (from_a ? track.nab_call_a : track.nab_call_b) reasons.push_back(reason(ReasonCode::already_so));
                } else if (c.action == 3) {
                    if (!(from_a ? track.nab_call_a : track.nab_call_b)) reasons.push_back(reason(ReasonCode::already_so));
                } else if (c.action == 5) {
                    const bool proved = std::any_of(in.signals.begin(), in.signals.end(), [&](const Signal& signal) {
                        if (signal.kind != SignalKind::entry || signal.station != c.station ||
                            signal.stretch != c.stretch || signal.stretch_track != c.track) return false;
                        const auto& live = st.signals[ix(static_cast<SignalId>(&signal - in.signals.data()))];
                        return live.arrival_proved && live.shown == Aspect::red;
                    });
                    if (!proved) reasons.push_back(reason(ReasonCode::nab_not_proved, ref(c.stretch, c.track)));
                }
            },
        },
        command.body);
}

void World::Impl::execute(const Command& command, Reply& reply) {
    const auto now = st.tick;
    const auto* by = &command.actor;
    std::visit(
        overloaded{
            [&](const SetRoute& c) {
                const auto* r = find_route(c);
                const auto route = static_cast<RouteId>(r - in.routes.data());
                const bool waits = !reply.reasons.empty();
                const auto id = create(route, command.actor, command.id, RouteInstanceId::none, Phase::waiting);
                auto& inst = *st.instance(id);
                inst.auto_working = c.auto_working && c.kind == RouteKind::train;
                if (!by_hand(command.actor)) inst.source = c.source;
                reply.instance = id;
                if (waits) {
                    inst.why = reply.reasons.front();
                    reply.outcome = Outcome::queued;
                    say(JournalKind::command, r->station,
                        trf("%s is in the queue: %s", describe(command.body, in, st).c_str(), describe(reply.reasons, in, &st).c_str()), by);
                } else {
                    lock(inst);
                }
            },
            [&](const CancelRoute& c) {
                cancel(*st.instance(c.instance), by);
            },
            [&](const ArtificialRelease& c) {
                std::uint32_t longest = 0;
                for (const auto sec : c.sections) {
                    auto& s = st.sections[ix(sec)];
                    auto* inst = st.instance(s.locked_by);
                    const bool train = !inst || in.at(inst->route).kind == RouteKind::train;
                    const auto delay = train ? settings.release_train : settings.release_shunting;
                    longest = std::max(longest, delay);
                    s.release_at = now + delay;
                    touch(sec);
                    if (inst && inst->auto_working) {
                        inst->auto_working = false;
                        touch(*inst);
                    }
                }
                say(JournalKind::responsible, in.at(c.sections.front()).station,
                    trf("Artificial release of %s: the time delay is %s. Reason: %s", names(c.sections, in).c_str(), span_text(longest).c_str(),
                        command.reason.c_str()),
                    by);
            },
            [&](const ThrowSwitch& c) {
                const auto& def = in.at(c.sw);
                start_throw(c.sw, c.minus);
                if (def.pair != SwitchId::none) start_throw(def.pair, c.minus);
                const auto numbers = def.pair == SwitchId::none ? def.number : def.number + "/" + in.at(def.pair).number;
                if (c.auxiliary)
                    say(JournalKind::responsible, def.station,
                        trf("Auxiliary throw of switch %s to %s. Reason: %s", numbers.c_str(), c.minus ? tr("minus") : tr("plus"), command.reason.c_str()),
                        by);
                else say(JournalKind::command, def.station, trf("Switch %s is thrown to %s", numbers.c_str(), c.minus ? tr("minus") : tr("plus")), by);
            },
            [&](const Block& c) {
                StationId station = StationId::none;
                switch (c.object.kind) {
                case ObjectRef::section:
                    st.sections[c.object.id].blocked = c.on;
                    touch(static_cast<SectionId>(c.object.id));
                    station = in.sections[c.object.id].station;
                    break;
                case ObjectRef::sw:
                    st.switches[c.object.id].blocked = c.on;
                    touch(static_cast<SwitchId>(c.object.id));
                    station = in.switches[c.object.id].station;
                    break;
                case ObjectRef::signal:
                    st.signals[c.object.id].blocked = c.on;
                    touch(static_cast<SignalId>(c.object.id));
                    station = in.signals[c.object.id].station;
                    break;
                default: break;
                }
                const auto name = name_of(c.object, in, &st);
                if (c.on) say(JournalKind::command, station, trf("%s is blocked", name.c_str()), by);
                else say(JournalKind::command, station, trf("%s is unblocked", name.c_str()), by);
            },
            [&](const Invitation& c) {
                if (c.held) {
                    // A beat of the held button: the lamp stays lit.
                    for (auto& inst : st.routes)
                        if (inst.invitation && inst.phase != Phase::waiting && in.at(inst.route).start == c.signal) inst.beat_at = now;
                    return;
                }
                const auto* r = find_route(c.signal, c.end, RouteKind::train);
                const auto id = create(static_cast<RouteId>(r - in.routes.data()), command.actor, command.id, RouteInstanceId::none, Phase::waiting);
                auto& inst = *st.instance(id);
                inst.invitation = true;
                reply.instance = id;
                lock(inst);
                say(JournalKind::responsible, r->station,
                    trf("Invitation %s: the route is locked, the light burns while the right button is held. Reason: %s", r->name.c_str(),
                        command.reason.c_str()),
                    by);
            },
            [&](const ChangeDirection& c) {
                auto& t = st.stretches[ix(c.stretch)][c.track];
                const auto& stretch = in.at(c.stretch);
                t.asked = static_cast<std::int8_t>(-t.dir);
                // The station that sends now gives its consent: by itself where nobody sits, or where the same hand does.
                const auto other = t.dir > 0 ? stretch.a : stretch.b;
                const bool by_itself = other == StationId::none || st.stations[ix(other)].control == Control::nobody || controls(command.actor, other);
                const auto name = name_of(ref(c.stretch, c.track), in, &st);
                if (by_itself) {
                    say(JournalKind::command, StationId::none, trf("Change of direction, %s: the consent is given, the direction is changing", name.c_str()), by);
                    start_change(c.stretch, c.track);
                } else {
                    say(JournalKind::command, StationId::none,
                        trf("Change of direction, %s: waits for the consent of station %s", name.c_str(), in.at(other).name.c_str()), by);
                }
                touch(c.stretch, c.track);
            },
            [&](const ForceChangeDirection& c) {
                auto& t = st.stretches[ix(c.stretch)][c.track];
                t.asked = static_cast<std::int8_t>(-t.dir);
                const auto name = name_of(ref(c.stretch, c.track), in, &st);
                say(JournalKind::command, StationId::none,
                    trf("Forced change of direction, %s: neighbour's consent bypassed; the direction is changing", name.c_str()), by);
                start_change(c.stretch, c.track);
                touch(c.stretch, c.track);
            },
            [&](const GiveConsent& c) {
                auto& t = st.stretches[ix(c.stretch)][c.track];
                const auto name = name_of(ref(c.stretch, c.track), in, &st);
                if (c.on) {
                    say(JournalKind::command, StationId::none, trf("Consent is given, %s: the direction is changing", name.c_str()), by);
                    start_change(c.stretch, c.track);
                } else {
                    t.asked = 0;
                    say(JournalKind::command, StationId::none, trf("Consent is refused, %s: the direction stays", name.c_str()), by);
                }
                touch(c.stretch, c.track);
            },
            [&](const CloseTrack& c) {
                st.sections[ix(c.section)].closed = c.closed;
                touch(c.section);
                const auto& s = in.at(c.section);
                const auto& name = s.track.empty() ? s.name : s.track;
                if (c.closed) say(JournalKind::command, s.station, trf("Track %s is closed for traffic", name.c_str()), by);
                else say(JournalKind::responsible, s.station, trf("Track %s is opened for traffic. Reason: %s", name.c_str(), command.reason.c_str()), by);
            },
            [&](const SetAutoWorking& c) {
                auto& inst = *st.instance(c.instance);
                inst.auto_working = c.on;
                touch(inst);
                const auto& r = in.at(inst.route);
                if (c.on) say(JournalKind::command, r.station, trf("Auto working is on: %s", r.name.c_str()), by);
                else say(JournalKind::command, r.station, trf("Auto working is off: %s", r.name.c_str()), by);
            },
            [&](const Handover& c) {
                auto& s = st.stations[ix(c.station)];
                s.directive = true;
                s.directive_by_server = false;
                s.directive_to = c.to_role == Role::dsp ? Control::dsp : Control::dc;
                s.directive_user = c.to_role == Role::dsp ? c.to_user : s.user;
                s.request_user = 0;
                touch(c.station);
                const auto& name = in.at(c.station).name;
                if (c.to_role == Role::dsp) say(JournalKind::command, c.station, trf("Directive: station %s goes to the DSP on autonomous control; waits for «Принять»", name.c_str()), by);
                else say(JournalKind::command, c.station, trf("Directive: station %s goes to central control; waits for «Принять»", name.c_str()), by);
                // Nobody sits there to accept a return to central control: it passes at once.
                if (c.to_role != Role::dsp && s.control != Control::dsp) {
                    s.control = Control::dc;
                    s.user = 0;
                    s.directive = false;
                    say(JournalKind::event, c.station, trf("Station %s is under central control", name.c_str()));
                }
            },
            [&](const RequestControl& c) {
                auto& s = st.stations[ix(c.station)];
                const auto& name = in.at(c.station).name;
                if (!c.on) {
                    s.request_user = 0;
                    touch(c.station);
                    say(JournalKind::command, c.station, trf("The request for control of station %s is declined", name.c_str()), by);
                    return;
                }
                s.request_user = command.actor.user;
                say(JournalKind::command, c.station, trf("The DSP asks for control of station %s", name.c_str()), by);
                if (!s.dnc) {
                    s.directive = true;
                    s.directive_by_server = true;
                    s.directive_to = Control::dsp;
                    s.directive_user = command.actor.user;
                    s.request_user = 0;
                    say(JournalKind::event, c.station, trf("No DNC on the line: the server gives the directive for station %s itself", name.c_str()));
                }
                touch(c.station);
            },
            [&](const AcceptControl& c) {
                auto& s = st.stations[ix(c.station)];
                const auto& name = in.at(c.station).name;
                if (c.accept) {
                    s.control = s.directive_to;
                    s.user = s.directive_to == Control::dsp ? s.directive_user : 0;
                    if (s.control == Control::dsp) say(JournalKind::command, c.station, trf("Station %s: the DSP has taken control (autonomous)", name.c_str()), by);
                    else say(JournalKind::command, c.station, trf("Station %s is handed to central control", name.c_str()), by);
                } else {
                    say(JournalKind::command, c.station, trf("Station %s: the DSP has refused the directive", name.c_str()), by);
                }
                s.directive = false;
                s.directive_by_server = false;
                s.directive_user = 0;
                touch(c.station);
            },
            [&](const Reopen& c) {
                for (auto& inst : st.routes) {
                    if (inst.phase == Phase::waiting || in.at(inst.route).start != c.signal) continue;
                    if (inst.phase == Phase::closed_by_train) {
                        std::fill(inst.progress.begin(), inst.progress.end(), static_cast<std::uint8_t>(0));
                        inst.phase = Phase::locked_full;
                    }
                    inst.needs_reopen = false;
                    touch(inst);
                    say(JournalKind::command, in.at(inst.route).station, trf("Reopening of signal %s", in.at(c.signal).name.c_str()), by);
                }
            },
            [&](const ShuntBeyond& c) {
                const auto* r = in.beyond_route(c.start, c.entry);
                const auto id = create(static_cast<RouteId>(r - in.routes.data()), command.actor, command.id, RouteInstanceId::none, Phase::waiting);
                auto& inst = *st.instance(id);
                reply.instance = id;
                const auto& start = in.at(c.start).name;
                const auto& entry = in.at(c.entry).name;
                (void)inst;
                const auto sec = past(c.entry);
                if (beyond_kind(in, st, c.entry) == BeyondKind::staff)
                    say(JournalKind::responsible, r->station,
                        trf("Shunting beyond entry signal %s from %s with the key-staff of %s. Reason: %s", entry.c_str(), start.c_str(),
                            sec != SectionId::none && in.at(sec).stretch != StretchId::none
                                ? name_of(ref(in.at(sec).stretch, in.at(sec).stretch_track), in, &st).c_str()
                                : tr("the stretch"),
                            command.reason.c_str()),
                        by);
                else if (command.actor.role == Role::dnc)
                    say(JournalKind::command, r->station,
                        trf("Shunting beyond entry signal %s from %s by the right track: the verbal permission of the DNC", entry.c_str(), start.c_str()), by);
                else
                    say(JournalKind::command, r->station,
                        trf("Shunting beyond entry signal %s from %s by the right track: the verbal permission of the DSP", entry.c_str(), start.c_str()), by);
                if (const auto missing = beyond_consents(*r, command.actor); missing != 0) {
                    auto& waiting = *st.instance(id);
                    waiting.consent_wanted = true;
                    waiting.consent_missing = missing;
                    waiting.why = reason(ReasonCode::beyond_consent, ref(c.entry), {}, true);
                    touch(waiting);
                    reply.outcome = Outcome::queued;
                    reply.reasons = {waiting.why};
                    const auto neighbour = beyond_neighbour(in, c.entry);
                    if ((missing & 2) != 0 && (missing & 1) != 0)
                        say(JournalKind::event, r->station,
                            trf("Shunting beyond entry signal %s waits for the consent of the DSP of %s and of the DNC", entry.c_str(), in.at(neighbour).name.c_str()));
                    else if ((missing & 2) != 0)
                        say(JournalKind::event, r->station,
                            trf("Shunting beyond entry signal %s waits for the consent of the DSP of %s", entry.c_str(), in.at(neighbour).name.c_str()));
                    else say(JournalKind::event, r->station, trf("Shunting beyond entry signal %s waits for the DNC's consent", entry.c_str()));
                    return;
                }
                permit_beyond(*st.instance(id));
            },
            [&](const ConsentBeyond& c) {
                auto& inst = *st.instance(c.instance);
                const auto& r = in.at(inst.route);
                const auto& entry = in.at(r.end_signal).name;
                const auto neighbour = beyond_neighbour(in, r.end_signal);
                const auto bits = consent_of(inst, command.actor);
                const bool as_neighbour = command.actor.role == Role::dsp && neighbour != StationId::none;
                if (c.on) {
                    if (as_neighbour)
                        say(JournalKind::command, r.station,
                            trf("The DSP of %s consents to shunting beyond entry signal %s", in.at(neighbour).name.c_str(), entry.c_str()), by);
                    else if (command.actor.role == Role::dnc)
                        say(JournalKind::command, r.station, trf("The DNC consents to shunting beyond entry signal %s", entry.c_str()), by);
                    else say(JournalKind::command, r.station, trf("The server consents to shunting beyond entry signal %s", entry.c_str()), by);
                    inst.consent_missing = static_cast<std::uint8_t>(inst.consent_missing & ~bits);
                    if (inst.consent_missing == 0) permit_beyond(inst);
                    else touch(inst);
                    return;
                }
                if (as_neighbour)
                    say(JournalKind::command, r.station,
                        trf("The DSP of %s refuses shunting beyond entry signal %s", in.at(neighbour).name.c_str(), entry.c_str()), by);
                else if (command.actor.role == Role::dnc)
                    say(JournalKind::command, r.station, trf("The DNC refuses shunting beyond entry signal %s", entry.c_str()), by);
                else say(JournalKind::command, r.station, trf("The server refuses shunting beyond entry signal %s", entry.c_str()), by);
                const auto id = inst.id;
                std::erase_if(st.routes, [&](const RouteInstance& x) { return x.id == id; });
                log.routes.push_back(id);
            },
            [&](const NabArrival& c) {
                auto& signal = st.signals[ix(c.entry)];
                signal.arrival_pedal_seen = false;
                signal.arrival_proved = c.artificial;
                nab_detectors[ix(c.entry)].reset();
                touch(c.entry);
                const auto& entry = in.at(c.entry);
                if (!c.artificial && entry.behind != SectionId::none) {
                    const auto& section = in.at(entry.behind);
                    if (section.stretch != StretchId::none && section.stretch_track < st.stretches[ix(section.stretch)].size()) {
                        auto& track = st.stretches[ix(section.stretch)][section.stretch_track];
                        if (entry.dir > 0) {
                            track.nab_departed_a_to_b = false;
                            track.nab_consent_a_to_b = false;
                        } else {
                            track.nab_departed_b_to_a = false;
                            track.nab_consent_b_to_a = false;
                        }
                        touch(section.stretch, section.stretch_track);
                    }
                }
                if (c.artificial)
                    say(JournalKind::responsible, entry.station,
                        trf("Artificial НАБ arrival proving at %s. Reason: %s", entry.name.c_str(), command.reason.c_str()), by);
                else
                    say(JournalKind::command, entry.station,
                        trf("Arrival block signal is sent from %s", entry.name.c_str()), by);
            },
            [&](const NabControl& c) {
                auto& track = st.stretches[ix(c.stretch)][c.track];
                const bool from_a = c.station == in.at(c.stretch).a;
                const auto& stretch = in.at(c.stretch);
                const auto& track_name = stretch.tracks[c.track].name;
                const auto neighbour = from_a ? stretch.b : stretch.a;
                const auto neighbour_name = neighbour == StationId::none ? std::string("кінець лінії") : in.at(neighbour).name;
                switch (c.action) {
                case 0:
                    // The station granting consent is the receiving end of the
                    // requested movement. Set its direction and clear the opposite
                    // relay so stale state cannot light both ДС/ПС lamp pairs.
                    if (from_a) {
                        track.nab_consent_b_to_a = true;
                        track.nab_consent_a_to_b = false;
                    } else {
                        track.nab_consent_a_to_b = true;
                        track.nab_consent_b_to_a = false;
                    }
                    say(JournalKind::command, c.station,
                        trf("НАБ: %s gives consent to station %s, track %s", in.at(c.station).name.c_str(), neighbour_name.c_str(), track_name.c_str()), by);
                    break;
                case 1:
                    if (from_a) track.nab_consent_b_to_a = false;
                    else track.nab_consent_a_to_b = false;
                    say(JournalKind::command, c.station,
                        trf("НАБ: %s cancels consent for station %s, track %s", in.at(c.station).name.c_str(), neighbour_name.c_str(), track_name.c_str()), by);
                    break;
                case 2:
                    if (from_a) track.nab_call_a = true;
                    else track.nab_call_b = true;
                    say(JournalKind::bell, c.station,
                        trf("НАБ: %s calls neighbouring station %s, track %s (КВ)", in.at(c.station).name.c_str(), neighbour_name.c_str(), track_name.c_str()), by);
                    break;
                case 3:
                    if (from_a) track.nab_call_a = false;
                    else track.nab_call_b = false;
                    say(JournalKind::command, c.station,
                        trf("НАБ: %s cancels the call to station %s, track %s (КО)", in.at(c.station).name.c_str(), neighbour_name.c_str(), track_name.c_str()), by);
                    break;
                case 4:
                    ++track.nab_aux_count;
                    say(JournalKind::command, c.station,
                        trf("НАБ: auxiliary ВК operated at %s, track %s (operation %u)", in.at(c.station).name.c_str(), track_name.c_str(), track.nab_aux_count), by);
                    break;
                case 5: { // ДП: receiving station acknowledges the proved arrival.
                    SignalId proved_entry = SignalId::none;
                    for (std::size_t i = 0; i < in.signals.size(); ++i) {
                        const auto& entry = in.signals[i];
                        if (entry.kind == SignalKind::entry && entry.station == c.station &&
                            entry.stretch == c.stretch && entry.stretch_track == c.track &&
                            st.signals[i].arrival_proved && st.signals[i].shown == Aspect::red) {
                            proved_entry = static_cast<SignalId>(i);
                            break;
                        }
                    }
                    if (proved_entry != SignalId::none) {
                        auto& arrival = st.signals[ix(proved_entry)];
                        arrival.arrival_pedal_seen = false;
                        arrival.arrival_proved = false;
                        nab_detectors[ix(proved_entry)].reset();
                        touch(proved_entry);
                        const auto& entry = in.at(proved_entry);
                        if (entry.dir > 0) {
                            track.nab_departed_a_to_b = false;
                            track.nab_consent_a_to_b = false;
                        } else {
                            track.nab_departed_b_to_a = false;
                            track.nab_consent_b_to_a = false;
                        }
                        say(JournalKind::command, c.station,
                            trf("НАБ: ДП at %s acknowledges the complete arrival from %s on track %s; ФП and arrival lamps reset",
                                in.at(c.station).name.c_str(), neighbour_name.c_str(), track_name.c_str()), by);
                        say(JournalKind::bell, neighbour,
                            trf("НАБ: arrival acknowledgement received from %s on track %s", in.at(c.station).name.c_str(), track_name.c_str()), by);
                    }
                    break;
                }
                default: break;
                }
                touch(c.stretch, c.track);
            },
        },
        command.body);
}

void World::Impl::cancel(RouteInstance& inst, const Actor* by) {
    const auto& r = in.at(inst.route);
    const auto key_of = [&]() -> std::string {
        // The key-staff's track, where this instance holds one.
        if (!r.beyond_entry || inst.consent_wanted || beyond_kind(in, st, r.end_signal) != BeyondKind::staff) return {};
        const auto sec = past(r.end_signal);
        if (sec == SectionId::none || in.at(sec).stretch == StretchId::none) return {};
        return name_of(ref(in.at(sec).stretch, in.at(sec).stretch_track), in, &st);
    };
    if (inst.phase == Phase::beyond) {
        if (const auto key = key_of(); !key.empty())
            say(JournalKind::command, r.station,
                trf("The key-staff of %s is put back: shunting beyond entry signal %s is over, the stretch is free", key.c_str(), in.at(r.end_signal).name.c_str()),
                by);
        else
            say(JournalKind::command, r.station,
                trf("Shunting beyond entry signal %s is over: the stretch's track is free for trains", in.at(r.end_signal).name.c_str()), by);
        const auto id = inst.id;
        std::erase_if(st.routes, [&](const RouteInstance& x) { return x.id == id; });
        log.routes.push_back(id);
        return;
    }
    if (inst.phase == Phase::waiting) {
        say(JournalKind::command, r.station, trf("Route %s is taken out of the queue", r.name.c_str()), by);
        const auto id = inst.id;
        std::erase_if(st.routes, [&](const RouteInstance& x) { return x.id == id; });
        log.routes.push_back(id);
        return;
    }
    // The move did not go: its key-staff goes back with the cancel.
    if (const auto key = key_of(); !key.empty() && inst.phase != Phase::cancelling)
        say(JournalKind::event, r.station, trf("The key-staff of %s is put back: the move did not go out", key.c_str()));
    bool approach = false;
    for (const auto sec : in.at(r.start).approach) approach = approach || occupied(sec);
    const auto delay = !approach ? settings.cancel_free : r.kind == RouteKind::train ? settings.cancel_train : settings.cancel_shunting;
    inst.phase = Phase::cancelling;
    inst.signal_open = false;
    inst.lit = false;
    inst.beat_at = 0;
    inst.auto_working = false;
    inst.timer_until = st.tick + delay;
    touch(inst);
    say(JournalKind::command, r.station, trf("Cancel of route %s: the signal is closed, the time delay is %s", r.name.c_str(), span_text(delay).c_str()),
        by);
}

bool World::Impl::yields(const RouteInstance& inst) const {
    if (!inst.auto_working || inst.invitation || inst.beyond_entered) return false;
    if (inst.phase != Phase::locked_full && inst.phase != Phase::throwing && inst.phase != Phase::open) return false;
    for (const auto p : inst.progress)
        if (p != 0) return false;
    for (const auto sec : in.at(in.at(inst.route).start).approach)
        if (occupied(sec)) return false;
    return true;
}

void World::Impl::direction_obstacles(StretchId stretch, std::uint8_t track, std::vector<Reason>& reasons) const {
    const auto subject = ref(stretch, track);
    for (const auto sec : in.at(stretch).tracks[track].sections)
        if (occupied(sec)) {
            reasons.push_back(reason(ReasonCode::stretch_occupied, subject, ref(sec)));
            break;
        }
    for (const auto& inst : st.routes) {
        const auto& r = in.at(inst.route);
        if (inst.phase == Phase::waiting || r.cls != RouteClass::departure || r.stretch != stretch || r.stretch_track != track) continue;
        if (yields(inst)) continue;
        reasons.push_back(reason(ReasonCode::stretch_departure, subject, ref(inst.route)));
        break;
    }
    if (const auto* out = beyond_over(stretch, track)) reasons.push_back(reason(ReasonCode::beyond_permitted, ref(in.at(out->route).end_signal)));
}

void World::Impl::start_change(StretchId stretch, std::uint8_t track) {
    // Collected first: a cancel may take an instance out of the list.
    std::vector<RouteInstanceId> giving_way;
    for (const auto& inst : st.routes) {
        const auto& r = in.at(inst.route);
        if (inst.phase != Phase::waiting && r.cls == RouteClass::departure && r.stretch == stretch && r.stretch_track == track && yields(inst))
            giving_way.push_back(inst.id);
    }
    for (const auto id : giving_way)
        if (auto* inst = st.instance(id)) cancel(*inst, nullptr);
    st.stretches[ix(stretch)][track].changing_until = st.tick + settings.direction_change;
    touch(stretch, track);
}

Reply World::Impl::handle(const Command& command) {
    Reply reply;
    reply.command = command.id;
    reply.actor = command.actor;
    const auto station = station_of(command.body);
    const auto refuse = [&](std::vector<Reason> reasons) {
        reply.outcome = Outcome::refused;
        reply.reasons = std::move(reasons);
        say(JournalKind::refusal, station,
            trf("Refused: %s: %s", describe(command.body, in, st).c_str(), describe(reply.reasons, in, &st).c_str()), &command.actor);
        return reply;
    };
    // Who may.
    // A seat answers for its stations only: a ДСП for his own, a ДНЦ for those of his dispatch sections.
    const bool above = command.actor.role == Role::admin || command.actor.role == Role::server;
    const bool own = above || station == StationId::none || command.actor.answers_for(station);
    const bool allowed = std::visit(overloaded{[&](const Handover&) { return above || (command.actor.role == Role::dnc && own); },
                                               [&](const ForceChangeDirection&) { return command.actor.role == Role::dnc && own; },
                                               [&](const RequestControl& c) {
                                                   return c.on ? command.actor.role == Role::dsp && own : command.actor.role != Role::automation && own;
                                               },
                                               [&](const AcceptControl&) { return command.actor.role == Role::dsp && own; },
                                               [&](const ConsentBeyond& c) {
                                                   // The ДНЦ, or the ДСП who holds the station the stretch leads to.
                                                   const auto* inst = st.instance(c.instance);
                                                   return above || !inst || (command.actor.role == Role::dnc && own) || consent_of(*inst, command.actor) != 0;
                                               },
                                               [&](const auto&) { return controls(command.actor, station); }},
                                    command.body);
    if (!allowed && !own && command.actor.role == Role::dnc) return refuse({reason(ReasonCode::not_your_section, ref(station))});
    if (!allowed) return refuse({reason(ReasonCode::not_your_station, station == StationId::none ? ObjectRef{} : ref(station),
                                        station == StationId::none ? ObjectRef{} : ref(station))});

    std::vector<Reason> reasons, effects;
    conditions(command, reasons, effects);
    const bool is_route = std::holds_alternative<SetRoute>(command.body);
    if (is_route) {
        const auto& c = std::get<SetRoute>(command.body);
        const bool hard = std::any_of(reasons.begin(), reasons.end(), [](const Reason& r) { return !r.waits; });
        // A console's route that cannot be locked now is refused with its reason, under both sets of
        // rules (rules 11; an МПЦ has no queue). The queue is for what nobody gives by hand: the
        // server's own routes, a station's automation. (Auto working and «Выезд за входной» wait by
        // themselves: World::Impl::progress, ShuntBeyond.)
        if (hard || (!reasons.empty() && (!c.queue_if_waiting || by_hand(command.actor)))) return refuse(std::move(reasons));
        reply.reasons = std::move(reasons);
        execute(command, reply);
        return reply;
    }
    if (!reasons.empty()) return refuse(std::move(reasons));
    if (!responsible(command.body, in, st)) {
        execute(command, reply);
        return reply;
    }

    // A responsible command: the first step checks and gives the token, the second executes.
    const auto hash = body_hash(command.body, in);
    std::vector<std::pair<ObjectRef, std::uint32_t>> revs;
    touched(command.body, revs);
    const auto ask = [&](bool changed) {
        Confirmation c;
        c.token = random() | 1u;
        c.actor = command.actor;
        c.body = hash;
        c.revs = revs;
        c.expires = st.tick + settings.confirm;
        confirmations.push_back(c);
        reply.outcome = Outcome::needs_confirmation;
        reply.confirm_token = c.token;
        reply.reasons.clear();
        if (changed) reply.reasons.push_back(reason(ReasonCode::state_changed));
        reply.reasons.insert(reply.reasons.end(), effects.begin(), effects.end());
        return reply;
    };
    if (command.confirm == 0) return ask(false);
    const auto found = std::find_if(confirmations.begin(), confirmations.end(), [&](const Confirmation& c) { return c.token == command.confirm; });
    if (found == confirmations.end() || !(found->actor == command.actor) || found->body != hash || found->expires < st.tick)
        return refuse({reason(ReasonCode::token_invalid)});
    if (command.reason.empty()) return refuse({reason(ReasonCode::needs_reason)});
    const bool same = found->revs == revs;
    confirmations.erase(found);
    if (!same) return ask(true);
    execute(command, reply);
    ResponsibleKind kind = ResponsibleKind::release;
    if (std::holds_alternative<ThrowSwitch>(command.body)) kind = ResponsibleKind::auxiliary_throw;
    else if (std::holds_alternative<Invitation>(command.body)) kind = ResponsibleKind::invitation;
    else if (std::holds_alternative<CloseTrack>(command.body)) kind = ResponsibleKind::open_track;
    else if (std::holds_alternative<ShuntBeyond>(command.body)) kind = ResponsibleKind::beyond_entry;
    else if (const auto* nab = std::get_if<NabArrival>(&command.body); nab && nab->artificial) kind = ResponsibleKind::nab_arrival;
    ++st.responsible[{static_cast<std::uint16_t>(station), static_cast<std::uint8_t>(kind)}];
    log.counters = true;
    return reply;
}

} // namespace openrts::signalling
