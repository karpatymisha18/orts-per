// Signals: the RTS script compiler (text assembly as RTS writes it), the VM
// rules, and the signal system on a synthetic track with a train.
#include <cmath>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include <openrts/core/installation.hpp>
#include <openrts/core/vfs.hpp>
#include <openrts/core/virtual_path.hpp>
#include <openrts/formats/rolling_stock.hpp>
#include <openrts/formats/route_database.hpp>
#include <openrts/formats/route_world.hpp>
#include <openrts/formats/signal_config.hpp>
#include <openrts/formats/signal_script.hpp>
#include <openrts/formats/track_database.hpp>
#include <openrts/formats/track_sections.hpp>
#include <openrts/simulation/signals.hpp>
#include <openrts/simulation/track_network.hpp>
#include <openrts/simulation/train.hpp>

namespace {

using namespace openrts;
using formats::SignalAspect;

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

// T_Head_YG of TestRoute_RTS and the assembly RTS wrote for it.
const std::string yg_source = R"(  header line padding for the 32-character start of the search
SCRIPT T_Head_YG

	extern float	block_state ();
	extern float	next_sig_lr ();
	extern float	def_draw_state ();
	extern float	state;
	extern float	draw_state;
	extern float	enabled;
	float		next_state;

	state = SIGASP_STOP_AND_PROCEED;
	next_state = next_sig_lr (SIGFN_NORMAL);
	if ((next_state ==# SIGASP_STOP_AND_PROCEED) || (next_state ==# SIGASP_RESTRICTING))
	{
		state = SIGASP_APPROACH_1;
	}
	else
	{
		state = SIGASP_CLEAR_2;
	}
	draw_state = def_draw_state (state);
	if (state >=# SIGASP_APPROACH_1)
	{
		if (next_state ==# SIGASP_APPROACH_2)
		{
			draw_state = 3;
		}
		else if ((next_state ==# SIGASP_APPROACH_3) || (next_state ==# SIGASP_CLEAR_1))
		{
			draw_state = 4;
		}
	}
)";

const std::string yg_assembly =
    "MOV BX,1\r\nMOV state,BX\r\nMOV BX,1\r\nPUSH BX\r\nCALL next_sig_lr,BX\r\nMOV next_state,BX\r\nMOV AX,next_state\r\n"
    "MOV BX,1\r\nCMPE AX,BX\r\nMOV BX,next_state\r\nMOV CX,2\r\nCMPE BX,CX\r\nOR AX,BX\r\nJZ if0\r\nMOV BX,3\r\n"
    "MOV state,BX\r\nJMP else0\r\n:if0\r\nMOV BX,7\r\nMOV state,BX\r\n:else0\r\nMOV BX,state\r\nPUSH BX\r\n"
    "CALL def_draw_state,BX\r\nMOV draw_state,BX\r\nMOV AX,state\r\nMOV BX,3\r\nCMPGE AX,BX\r\nJZ if0\r\n"
    "MOV AX,next_state\r\nMOV BX,4\r\nCMPE AX,BX\r\nJZ if1\r\nMOV BX,3\r\nMOV draw_state,BX\r\nJMP else1\r\n:if1\r\n"
    "MOV AX,next_state\r\nMOV BX,5\r\nCMPE AX,BX\r\nMOV BX,next_state\r\nMOV CX,6\r\nCMPE BX,CX\r\nOR AX,BX\r\n"
    "JZ if2\r\nMOV BX,4\r\nMOV draw_state,BX\r\nJMP else2\r\n:if2\r\n:else2\r\n:else1\r\nJMP else0\r\n:if0\r\n:else0\r\n";

void test_signal_block_system() {
    using formats::SignalBlockSystem;
    check(formats::signal_block_system("predupr") == SignalBlockSystem::semi_automatic, "НАБ: predupr");
    check(formats::signal_block_system("PREDUP_ABC") == SignalBlockSystem::semi_automatic, "НАБ: predup* is case-insensitive");
    check(formats::signal_block_system("T_Head_YG") == SignalBlockSystem::semi_automatic, "НАБ: T_Head_YG");
    check(formats::signal_block_system("T_Head_PS45_YG") == SignalBlockSystem::semi_automatic, "НАБ: T_Head_PS45_YG");
    check(formats::signal_block_system("T_Head_YG_R") == SignalBlockSystem::unknown, "NORMAL T_Head_YG_R is not НАБ");
    check(formats::signal_block_system("T_Head_YG_RW") == SignalBlockSystem::unknown, "NORMAL T_Head_YG_RW is not НАБ");
    check(formats::signal_block_system("T_Head_YGR") == SignalBlockSystem::automatic, "АБ: T_Head_YGR");
    formats::SignalType normal_yg;
    normal_yg.name = "t_head_yg_r";
    normal_yg.function = formats::SignalFunction::normal;
    check(formats::signal_block_system(normal_yg) == SignalBlockSystem::unknown, "parsed NORMAL YG head is not НАБ");
    formats::SignalType distance_yg;
    distance_yg.name = "t_head_yg";
    distance_yg.function = formats::SignalFunction::distance;
    check(formats::signal_block_system(distance_yg) == SignalBlockSystem::semi_automatic, "parsed DISTANCE YG head proves НАБ");
    check(formats::signal_block_system("PredVhod") == SignalBlockSystem::automatic, "АБ: PredVhod");
    check(formats::signal_block_system("vhod4L") == SignalBlockSystem::automatic, "АБ: входной сигнал vhod4L");
    check(formats::signal_block_system("prodABC") == SignalBlockSystem::automatic, "АБ: prod*");
    check(formats::signal_block_system("t_head_yrg") == SignalBlockSystem::automatic, "АБ: t_head_yrg");
    check(formats::signal_block_system("T_HEAD_YGR") == SignalBlockSystem::automatic, "АБ: t_head_ygr");
    check(formats::signal_block_system("proh3L_AB3") == SignalBlockSystem::automatic, "АБ: proh3L family");
    check(formats::signal_block_system("some_other_signal") == SignalBlockSystem::unknown, "unlisted script is not guessed");
    formats::SignalType route_override;
    route_override.name = "custom_signal_family";
    route_override.block_system = SignalBlockSystem::automatic;
    check(formats::signal_block_system(route_override) == SignalBlockSystem::automatic,
          "explicit route setting overrides an unrecognised signal family");
    route_override.block_system = SignalBlockSystem::semi_automatic;
    check(formats::signal_block_system(route_override) == SignalBlockSystem::semi_automatic,
          "explicit НАБ route setting overrides an АБ-like name");
    route_override.block_system = SignalBlockSystem::unknown;
    route_override.name = "T_Head_YG";
    check(formats::signal_block_system(route_override) == SignalBlockSystem::semi_automatic,
          "unknown explicit setting falls back to signal-family detection");
}

void test_compiler() {
    const auto file = formats::compile_signal_scripts(yg_source);
    check(file.scripts.size() == 1, "one script");
    if (file.scripts.empty()) return;
    const auto& script = file.scripts.front();
    check(script.ok(), "compiles: " + script.error);
    check(script.name == "t_head_yg", "script name lower-cased");
    check(script.assembly == yg_assembly, "assembly as RTS writes it");
    // Repeated labels: the second `JZ if0` jumps to the second `:if0`.
    std::vector<std::uint32_t> jz;
    for (std::size_t i = 0; i < script.code.size(); ++i) {
        if (script.code[i].op == formats::SignalOp::jz) jz.push_back(script.code[i].target);
    }
    // JZ if0 (the first :if0), JZ if0 (the second :if0, at the end), then
    // JZ if1 and JZ if2 in between.
    check(jz.size() == 4 && jz[0] < jz[2] && jz[2] < jz[3] && jz[3] < jz[1], "repeated labels resolve in order");

    // `a || b && c` is (a || b) && c: equal precedence, left to right.
    const auto precedence = formats::compile_signal_scripts(R"(  header line padding for the 32-character start of the search
SCRIPT P
	extern float state;
	float a;
	float b;
	float c;
	state = a || b && c;
)");
    check(!precedence.scripts.empty() && precedence.scripts.front().assembly
              == "MOV BX,a\r\nMOV CX,b\r\nOR BX,CX\r\nMOV CX,c\r\nAND BX,CX\r\nMOV state,BX\r\n",
          "|| and && share a precedence, applied left to right");
    // a, b and c are read before any write: the static check sees it.
    check(!precedence.scripts.empty() && precedence.scripts.front().reads_stale_local, "stale local detected");
}

// A straight 5 km track with three NORMAL signals facing forward.
std::unique_ptr<simulation::TrackNetwork> signal_track() {
    std::string placements;
    for (int i = 0; i < 10; ++i) placements += "1 0 0 0 0 1 1 00 0 0 0 0 " + std::to_string(i * 500.0) + " 0 0 0 ";
    const std::string database = "SIMISA@@@@@@@@@@JINX0T0t______\nTrackDB ( Serial ( 1 ) TrackNodes ( 3\n"
                                 "TrackNode ( 1 TrVectorNode ( TrVectorSections ( 10 " + placements
        + ") TrItemRefs ( 3 TrItemRef ( 0 ) TrItemRef ( 1 ) TrItemRef ( 2 ) ) ) TrPins ( 1 1 TrPin ( 2 1 ) TrPin ( 3 1 ) ) )\n"
          "TrackNode ( 2 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 TrPin ( 1 1 ) ) )\n"
          "TrackNode ( 3 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 TrPin ( 1 0 ) ) )\n"
          ") TrItemTable ( 3\n"
          "SignalItem ( TrItemId ( 0 ) TrItemSData ( 1000 00000002 ) TrSignalType ( 00000000 0 0 TestHead ) )\n"
          "SignalItem ( TrItemId ( 1 ) TrItemSData ( 2000 00000002 ) TrSignalType ( 00000000 0 0 TestHead ) )\n"
          "SignalItem ( TrItemId ( 2 ) TrItemSData ( 3000 00000002 ) TrSignalType ( 00000000 0 0 TestHead ) )\n"
          ") )\n";
    const std::string sections = "SIMISA@@@@@@@@@@JINX0T0t______\nTrackSections ( 1\n"
                                 "    TrackSection ( 1 SectionSize ( 1.5 500 ) )\n)\nTrackShapes ( 0 )\n";
    auto library = formats::parse_track_sections(sections);
    auto db = formats::parse_track_database(database);
    if (!library.ok() || !db.ok()) return nullptr;
    return std::make_unique<simulation::TrackNetwork>(std::move(db), std::move(library));
}

const std::string test_config = R"(SIMISA@@@@@@@@@@JINX0G0t______
LightsTab ( 1 LightsTabEntry ( "Red Light" colour ( 255 255 0 0 ) ) )
SignalTypes ( 1
	SignalType ( "TestHead"
		SignalFnType ( NORMAL )
		SignalLights ( 1 SignalLight ( 0 "Red Light" Position ( 0 3 0 ) Radius ( 0.1 ) ) )
		SignalDrawStates ( 3
			SignalDrawState ( 0 "Red" DrawLights ( 1 DrawLight ( 0 ) ) )
			SignalDrawState ( 1 "Yellow" )
			SignalDrawState ( 2 "Green" )
		)
		SignalAspects ( 3
			SignalAspect ( STOP "Red" )
			SignalAspect ( APPROACH_1 "Yellow" SpeedKPH ( 60 ) )
			SignalAspect ( CLEAR_2 "Green" )
		)
		SignalNumClearAhead ( 2 )
	)
)
SignalShapes ( 1
	SignalShape ( "test.s" "Test" SignalSubObjs ( 1 SignalSubObj ( 0 "HEAD" "Head" SigSubType ( SIGNAL_HEAD ) SigSubSType ( "TestHead" ) ) ) )
)
ScriptFiles ( ScriptFile ( sigscr.dat ) )
)";

const std::string test_scripts = R"(  header line padding for the 32-character start of the search
SCRIPT TestHead
	extern float block_state ();
	extern float next_sig_lr ();
	extern float def_draw_state ();
	extern float state;
	extern float draw_state;
	state = SIGASP_STOP;
	if (block_state () ==# BLOCK_CLEAR)
	{
		if (next_sig_lr (SIGFN_NORMAL) ==# SIGASP_STOP)
		{
			state = SIGASP_APPROACH_1;
		}
		else
		{
			state = SIGASP_CLEAR_2;
		}
	}
	draw_state = def_draw_state (state);
)";

const std::string engine_text = R"(Wagon ( loco Type ( Engine ) Mass ( 80t ) Size ( 3m 4m 20m ) WheelRadius ( 0.6m )
    Coupling ( Spring ( Stiffness ( 1e6 1e6 ) Damping ( 1e6 1e6 ) Break ( 1e7 1e7 ) r0 ( 0.1m 0.1m ) ) )
    Friction ( 1000 1 0 0 1 ) Adheasion ( 0.2 0.3 2 0 )
    BrakeEquipmentType ( "Triple_valve, Auxilary_reservoir" ) BrakeSystemType ( "Air_single_pipe" )
    MaxBrakeForce ( 100kN ) TripleValveRatio ( 2.5 ) MaxReleaseRate ( 20 ) MaxApplicationRate ( 30 )
    MaxAuxilaryChargingRate ( 2 ) BrakeCylinderPressureForMaxBrakeBrakeForce ( 55 ) )
Engine ( loco Type ( Electric ) MaxPower ( 2000kW ) MaxForce ( 200kN ) MaxVelocity ( 100km/h ) AirBrakesMainResVolume ( 30 ) ))";

void test_system() {
    auto network = signal_track();
    check(network != nullptr, "signal track builds");
    if (!network) return;
    auto config = std::make_shared<formats::SignalConfig>(formats::parse_signal_config(test_config));
    check(config->ok(), "test sigcfg: " + config->error);
    auto scripts = std::make_shared<formats::SignalScriptFile>(formats::compile_signal_scripts(test_scripts, config.get()));
    check(scripts->scripts.size() == 1 && scripts->scripts.front().ok(), "test script compiles");
    std::vector<formats::WorldObjectPlacement> signals;
    for (std::uint32_t i = 0; i < 3; ++i) {
        formats::WorldObjectPlacement placement{.kind = formats::WorldObjectKind::signal, .uid = i, .shape_file = "test.s"};
        placement.signal_units.push_back({.sub_object = 0, .track_item = i});
        signals.push_back(placement);
    }
    simulation::SignalSystem system(*network, config, scripts, signals);
    check(system.heads().size() == 3 && system.stats().unplaced == 0, "three placed heads");

    // No train: every block clear, no chain, so next_sig_lr gives STOP.
    system.update({}, simulation::train_step);
    for (const auto& head : system.heads()) check(head.aspect() == SignalAspect::approach_1, "free-running: APPROACH_1");
    check(system.heads()[0].speed > 16.0f && system.heads()[0].speed < 17.0f, "def_draw_state sets the speed (60 km/h)");

    // A train before the first signal: the chain clears from the far end.
    const auto engine = formats::parse_wagon(engine_text);
    simulation::Train train({{.definition = &engine}});
    std::string error;
    check(train.place(*network, 1, 500.0, true, &error), "train placed: " + error);
    const simulation::Train* trains[] = {&train};
    // Just put down, before its first step: taken in by take_new with no
    // time passing, the signal ahead known at once (the DLLs' first step);
    // once known, take_new does nothing.
    check(!system.ahead(train).valid, "a train just put down: no signal ahead before the signals take it");
    check(system.take_new(trains), "take_new runs for a train it has not seen");
    check(system.ahead(train).valid && system.ahead(train).object == 0 && system.ahead(train).aspect == SignalAspect::clear_2,
          "after take_new the train sees the first signal at CLEAR_2");
    check(!system.take_new(trains), "take_new does nothing for a train it knows");
    system.update(trains, simulation::train_step);
    check(system.heads()[2].aspect() == SignalAspect::approach_1, "last signal: APPROACH_1 (nothing beyond)");
    check(system.heads()[1].aspect() == SignalAspect::clear_2, "middle signal: CLEAR_2");
    check(system.heads()[0].aspect() == SignalAspect::clear_2, "first signal: CLEAR_2");
    const auto ahead = system.ahead(train);
    check(ahead.valid && ahead.object == 0 && std::abs(ahead.distance - 500.0) < 1.0 && ahead.aspect == SignalAspect::clear_2,
          "the train sees the first signal 500 m ahead at CLEAR_2");
    check(ahead.head == 0, "the head that gives it: the first signal's");

    // Drive past the first signal: it goes to STOP behind the train (its
    // block is occupied) and the pass is reported.
    auto driver = simulation::attach_keyboard_driver(train);
    driver->reverser = 1;
    driver->throttle = driver->notches;
    std::vector<simulation::SignalPass> passes;
    for (int i = 0; i < 20 * 120 && train.front_end()->offset() < 1100.0; ++i) {
        train.step();
        system.update(trains, simulation::train_step);
        for (const auto& pass : system.take_passes()) passes.push_back(pass);
    }
    check(train.front_end()->offset() >= 1100.0, "the train passed the first signal");
    check(passes.size() == 1 && passes.front().object == 0 && !passes.front().at_danger(), "one pass, not at danger");
    check(system.heads()[0].aspect() == SignalAspect::stop, "the first signal is at STOP behind the train");
    check(system.block_state(0) == 1, "its block is occupied");
    check(system.ahead(train).object == 1, "the next signal is the middle one");

    // Backing off a metre: the train last moved towards its rear (half a
    // metre turns it; less is a creep, Train::move_and_update). Another
    // train then leaves the middle signal to the free run (next_sig_lr gives
    // STOP: APPROACH_1); the player's train still runs the pass ahead of its
    // front (0x508520), so the signal keeps its aspect for the train
    // (CLEAR_2) - as RTS shows a shunting signal at ЗИП after backing off.
    driver->throttle = 0;
    driver->reverser = 0;
    train.add_velocity(-static_cast<float>(train.speed()) - 0.5f);
    for (int i = 0; i < 40; ++i) train.step();
    train.add_velocity(-static_cast<float>(train.speed()));
    system.update(trains, simulation::train_step);
    check(system.heads()[1].aspect() == SignalAspect::approach_1, "not the player's: the middle signal runs free (APPROACH_1)");
    system.set_player([&](const simulation::Train& t) { return t.id() == train.id(); });
    system.update(trains, simulation::train_step);
    check(system.heads()[1].aspect() == SignalAspect::clear_2, "the player's train keeps the signal ahead of its front (CLEAR_2)");
    check(system.ahead(train).object != 1, "what the train obeys still comes from the end it moves towards");
}

// Another train standing ahead (SignalSystem::other_train): openRTS's КЛУБ
// takes no codes of the signals beyond it (testers 2026-12-17).
void test_other_train() {
    auto network = signal_track();
    if (!network) return;
    auto config = std::make_shared<formats::SignalConfig>(formats::parse_signal_config(test_config));
    auto scripts = std::make_shared<formats::SignalScriptFile>(formats::compile_signal_scripts(test_scripts, config.get()));
    simulation::SignalSystem system(*network, config, scripts, {});
    const auto engine = formats::parse_wagon(engine_text);
    simulation::Train back({{.definition = &engine}});
    simulation::Train front({{.definition = &engine}});
    std::string error;
    check(back.place(*network, 1, 500.0, true, &error), "other train: the back one placed: " + error);
    check(front.place(*network, 1, 800.0, true, &error), "other train: the front one placed: " + error);
    const simulation::Train* trains[] = {&back, &front};
    system.update(trains, simulation::train_step);
    const auto gap = [](const simulation::Train& a, const simulation::Train& b) {
        return b.rear_end()->offset() - a.front_end()->offset();
    };
    const auto ahead = system.other_train(back, true, 2000.0);
    check(ahead && std::abs(*ahead - gap(back, front)) < 0.5,
          "other train: the one ahead stands " + std::to_string(gap(back, front)) + " m beyond the front (" +
              (ahead ? std::to_string(*ahead) : std::string("none")) + ")");
    const auto behind = system.other_train(front, false, 2000.0);
    check(behind && std::abs(*behind - gap(back, front)) < 0.5, "other train: the one behind the rear, as far");
    check(!system.other_train(front, true, 2000.0), "other train: none ahead of the front one (its own cars not counted)");
    check(!system.other_train(back, true, gap(back, front) - 10.0), "other train: none within a shorter reach");
}

// Modes and overrides (0x499948, 0x508520): an override replaces the
// script's aspect; FAILED skips the script and lights nothing; a train in
// shunting mode gives its chain SHUNT, which turns proceed aspects into
// RESTRICTING.
void test_modes() {
    auto network = signal_track();
    if (!network) return;
    auto config = std::make_shared<formats::SignalConfig>(formats::parse_signal_config(test_config));
    auto scripts = std::make_shared<formats::SignalScriptFile>(formats::compile_signal_scripts(test_scripts, config.get()));
    std::vector<formats::WorldObjectPlacement> signals;
    for (std::uint32_t i = 0; i < 3; ++i) {
        formats::WorldObjectPlacement placement{.kind = formats::WorldObjectKind::signal, .uid = i, .shape_file = "test.s"};
        placement.signal_units.push_back({.sub_object = 0, .track_item = i});
        signals.push_back(placement);
    }
    simulation::SignalSystem system(*network, config, scripts, signals);
    system.update({}, simulation::train_step);
    check(system.heads()[0].aspect() == SignalAspect::approach_1, "modes: free-running APPROACH_1 to start with");

    system.set_override(0, {.aspect = SignalAspect::clear_2});
    system.update({}, simulation::train_step);
    check(system.heads()[0].aspect() == SignalAspect::clear_2, "an override's aspect replaces the script's");
    system.clear_override(0);
    system.update({}, simulation::train_step);
    check(system.heads()[0].aspect() == SignalAspect::approach_1, "cleared: the script decides again");

    system.set_override(1, {.mode = simulation::SignalMode::failed});
    system.update({}, simulation::train_step);
    check(static_cast<int>(system.heads()[1].state) == 9 && system.heads()[1].draw_state < 0.0f,
          "FAILED: no script, aspect FAILED, no lights");
    system.clear_override(1);
    system.update({}, simulation::train_step);
    check(system.heads()[1].aspect() == SignalAspect::approach_1 && system.heads()[1].mode == 0.0f, "FAILED cleared");

    const auto engine = formats::parse_wagon(engine_text);
    simulation::Train train({{.definition = &engine}});
    std::string error;
    check(train.place(*network, 1, 500.0, true, &error), "modes: train placed: " + error);
    const simulation::Train* trains[] = {&train};
    system.update(trains, simulation::train_step);
    check(system.heads()[0].aspect() == SignalAspect::clear_2, "a train's chain: CLEAR_2");
    system.set_train_settings(train.id(), {.mode = simulation::SignalMode::shunt});
    system.update(trains, simulation::train_step);
    check(system.heads()[0].mode == 1.0f && system.heads()[0].aspect() == SignalAspect::restricting,
          "a shunting train: SHUNT, CLEAR_2 becomes RESTRICTING");
    check(system.ahead(train).aspect == SignalAspect::restricting, "and the train obeys RESTRICTING");
    system.set_train_settings(train.id(), {.mode = simulation::SignalMode::normal});
    system.update(trains, simulation::train_step);
    check(system.heads()[0].mode == 0.0f && system.heads()[0].aspect() == SignalAspect::clear_2, "back to NORMAL: CLEAR_2");
}

// The same head reading `enabled`, as the routes' scripts do: STOP unless
// the signal is enabled.
const std::string enabled_scripts = R"(  header line padding for the 32-character start of the search
SCRIPT TestHead
	extern float block_state ();
	extern float next_sig_lr ();
	extern float def_draw_state ();
	extern float state;
	extern float draw_state;
	extern float enabled;
	state = SIGASP_STOP;
	if (enabled)
	{
		if (block_state () ==# BLOCK_CLEAR)
		{
			if (next_sig_lr (SIGFN_NORMAL) ==# SIGASP_STOP)
			{
				state = SIGASP_APPROACH_1;
			}
			else
			{
				state = SIGASP_CLEAR_2;
			}
		}
	}
	draw_state = def_draw_state (state);
)";

// The RTS server's way (rts_server.exe, docs/reverse/dispatcher.md): signal
// units with the dispatcher's modes; a running head sees `enabled` = its
// mode and the units ahead.
void test_dispatched() {
    using simulation::UnitMode;
    auto network = signal_track();
    if (!network) return;
    auto config = std::make_shared<formats::SignalConfig>(formats::parse_signal_config(test_config));
    auto scripts = std::make_shared<formats::SignalScriptFile>(formats::compile_signal_scripts(enabled_scripts, config.get()));
    check(scripts->scripts.size() == 1 && scripts->scripts.front().ok(), "the script reading enabled compiles");
    std::vector<formats::WorldObjectPlacement> signals;
    for (std::uint32_t i = 0; i < 3; ++i) {
        formats::WorldObjectPlacement placement{.kind = formats::WorldObjectKind::signal, .uid = i, .shape_file = "test.s"};
        placement.signal_units.push_back({.sub_object = 0, .track_item = i});
        signals.push_back(placement);
    }
    simulation::SignalSystem system(*network, config, scripts, signals);
    system.set_dispatched(true);
    check(system.dispatched() && system.unit_count() == 3 && system.unit_items(1) == std::vector<std::uint32_t>{1} &&
              system.unit_of_item(2) == 2u,
          "dispatched: a unit per signal place, in the TDB's order");
    for (std::uint32_t u = 0; u < 3; ++u) {
        check(system.unit_mode(u) == UnitMode::manual && system.heads()[u].aspect() == SignalAspect::stop && system.heads()[u].enabled == 0.0f,
              "every unit manual at the start, its script run with enabled 0: STOP");
    }
    system.update({}, simulation::train_step);
    check(system.heads()[0].aspect() == SignalAspect::stop, "a manual unit runs no script");

    // Automatic block from the far end: each head sees the next unit.
    system.set_unit_mode(2, UnitMode::automatic);
    check(system.heads()[2].aspect() == SignalAspect::approach_1 && system.heads()[2].enabled == 2.0f,
          "the last unit under automatic block: APPROACH_1 (nothing beyond), enabled 2");
    system.set_unit_mode(1, UnitMode::automatic);
    check(system.heads()[1].aspect() == SignalAspect::clear_2, "the middle one sees the last at APPROACH_1: CLEAR_2");
    check(system.heads()[0].aspect() == SignalAspect::stop, "the first, manual, stays at STOP");

    // Open: its script runs with enabled 1.
    system.set_unit_mode(0, UnitMode::open);
    check(system.unit_mode(0) == UnitMode::open && system.heads()[0].aspect() == SignalAspect::clear_2 && system.heads()[0].enabled == 1.0f,
          "the first opened: CLEAR_2, enabled 1");

    // The last held at STOP by the dispatcher: the middle one follows at the
    // next step (it reads the unit ahead).
    system.hold_aspect(2, SignalAspect::stop, true);
    check(system.unit_pinned(2) && system.unit_mode(2) == UnitMode::manual, "held by the dispatcher: manual, pinned");
    system.update({}, simulation::train_step);
    check(system.heads()[1].aspect() == SignalAspect::approach_1, "the middle one sees it: APPROACH_1");
    // An aspect its type lacks: every head takes it, drawn as STOP.
    system.hold_aspect(2, SignalAspect::restricting, true);
    check(static_cast<int>(system.heads()[2].state) == 2 && system.heads()[2].draw_state == 0.0f,
          "RESTRICTING, which the type lacks: the aspect kept, STOP's draw state");
    system.update({}, simulation::train_step);
    check(system.heads()[1].aspect() == SignalAspect::clear_2, "the middle one sees RESTRICTING, not STOP: CLEAR_2");

    // A train passing the open first signal closes it (manual, STOP).
    const auto engine = formats::parse_wagon(engine_text);
    simulation::Train train({{.definition = &engine}});
    std::string error;
    check(train.place(*network, 1, 500.0, true, &error), "dispatched: train placed: " + error);
    const simulation::Train* trains[] = {&train};
    system.update(trains, simulation::train_step);
    check(system.heads()[0].aspect() == SignalAspect::clear_2 && system.unit_mode(0) == UnitMode::open, "open ahead of the train");
    auto driver = simulation::attach_keyboard_driver(train);
    driver->reverser = 1;
    driver->throttle = driver->notches;
    std::vector<std::uint32_t> closed;
    for (int i = 0; i < 20 * 120 && train.front_end()->offset() < 1100.0; ++i) {
        train.step();
        system.update(trains, simulation::train_step);
        for (const auto u : system.take_closed()) closed.push_back(u);
    }
    check(closed == std::vector<std::uint32_t>{0}, "the first unit closed as the train reached it");
    check(system.unit_mode(0) == UnitMode::manual && system.heads()[0].aspect() == SignalAspect::stop, "manual again: STOP behind the train");
    // The dispatched way keeps chains too, nothing evaluated (2026-11-30: a
    // train the server runs gave its DLLs' ALSN no signal): what the train
    // sees is the heads as the units set them.
    {
        const auto seen = system.ahead(train);
        const auto& positions = system.positions(train, true);
        bool same = true;
        if (seen.valid) {
            const auto h = system.objects()[seen.object].heads.front();
            same = seen.aspect == system.heads()[h].aspect();
        }
        check(same && (seen.valid == !positions.empty() || !seen.valid), "the dispatched way: the signals ahead as the units set them");
    }

    // Defaults (the route database's) back.
    system.set_defaults(0, {.mode = UnitMode::automatic});
    system.restore_defaults(0);
    check(system.unit_mode(0) == UnitMode::automatic && system.heads()[0].aspect() == SignalAspect::stop,
          "back to its default: automatic block, STOP with the train in its block");
    system.set_dispatched(false);
    system.update(trains, simulation::train_step);
    check(!system.dispatched() && system.ahead(train).valid, "off: the trains' chains again");
}

// A mast of two heads before a junction, one per way out (their links): a
// held aspect only the other way's head has goes to the set way's head as
// its nearest more restrictive one, the other way's head dark (testers
// 2026-12-12: CLEAR_2 asked, the main track's head went green and the side
// track's set route dark).
void test_hold_on_the_set_way() {
    // end 4 - [1: 1000 m, the mast at 500 m] - junction 2 - main [3] / side [5] - ends 6, 7.
    const std::string database =
        "SIMISA@@@@@@@@@@JINX0T0t______\nTrackDB ( Serial ( 1 ) TrackNodes ( 7\n"
        "TrackNode ( 1 TrVectorNode ( TrVectorSections ( 2 1 0 0 0 0 1 1 00 0 0 0 0 0 0 0 0 1 0 0 0 0 1 1 00 0 0 0 0 500 0 0 0 ) "
        "TrItemRefs ( 2 TrItemRef ( 0 ) TrItemRef ( 1 ) ) ) TrPins ( 1 1 TrPin ( 4 1 ) TrPin ( 2 1 ) ) )\n"
        "TrackNode ( 2 TrJunctionNode ( 0 7 0 ) UiD ( 0 0 9 0 0 0 0 0 1000 0 0 0 ) TrPins ( 1 2 TrPin ( 1 0 ) TrPin ( 3 1 ) TrPin ( 5 1 ) ) )\n"
        "TrackNode ( 3 TrVectorNode ( TrVectorSections ( 1 1 0 0 0 0 1 1 00 0 0 0 0 1000 0 0 0 ) ) TrPins ( 1 1 TrPin ( 2 0 ) TrPin ( 6 1 ) ) )\n"
        "TrackNode ( 4 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 TrPin ( 1 1 ) ) )\n"
        "TrackNode ( 5 TrVectorNode ( TrVectorSections ( 1 1 0 0 0 0 1 1 00 0 0 5 0 1000 0 0 0 ) ) TrPins ( 1 1 TrPin ( 2 0 ) TrPin ( 7 1 ) ) )\n"
        "TrackNode ( 6 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 TrPin ( 3 0 ) ) )\n"
        "TrackNode ( 7 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 TrPin ( 5 0 ) ) )\n"
        ") TrItemTable ( 2\n"
        "SignalItem ( TrItemId ( 0 ) TrItemSData ( 500 00000002 ) TrSignalType ( 00000000 0 0 TestHead ) TrSignalDirs ( 1 TrSignalDir ( 2 0 0 0 ) ) )\n"
        "SignalItem ( TrItemId ( 1 ) TrItemSData ( 500 00000002 ) TrSignalType ( 00000000 0 0 TestSide ) TrSignalDirs ( 1 TrSignalDir ( 2 0 1 0 ) ) )\n"
        ") )\n";
    const std::string sections = "SIMISA@@@@@@@@@@JINX0T0t______\nTrackSections ( 1\n"
                                 "    TrackSection ( 1 SectionSize ( 1.5 500 ) )\n)\nTrackShapes ( 0 )\n";
    auto library = formats::parse_track_sections(sections);
    auto db = formats::parse_track_database(database);
    check(library.ok() && db.ok(), "the junction track parses");
    if (!library.ok() || !db.ok()) return;
    simulation::TrackNetwork network(std::move(db), std::move(library));
    const std::string config_text = R"(SIMISA@@@@@@@@@@JINX0G0t______
LightsTab ( 1 LightsTabEntry ( "Red Light" colour ( 255 255 0 0 ) ) )
SignalTypes ( 2
	SignalType ( "TestHead"
		SignalFnType ( NORMAL )
		SignalLights ( 1 SignalLight ( 0 "Red Light" Position ( 0 3 0 ) Radius ( 0.1 ) ) )
		SignalDrawStates ( 3
			SignalDrawState ( 0 "No" )
			SignalDrawState ( 1 "Yellow" DrawLights ( 1 DrawLight ( 0 ) ) )
			SignalDrawState ( 2 "Green" DrawLights ( 1 DrawLight ( 0 ) ) )
		)
		SignalAspects ( 3
			SignalAspect ( STOP "No" )
			SignalAspect ( APPROACH_1 "Yellow" )
			SignalAspect ( CLEAR_2 "Green" )
		)
	)
	SignalType ( "TestSide"
		SignalFnType ( NORMAL )
		SignalLights ( 1 SignalLight ( 0 "Red Light" Position ( 0 2 0 ) Radius ( 0.1 ) ) )
		SignalDrawStates ( 2
			SignalDrawState ( 0 "No" )
			SignalDrawState ( 1 "Yellow" DrawLights ( 1 DrawLight ( 0 ) ) )
		)
		SignalAspects ( 2
			SignalAspect ( STOP "No" )
			SignalAspect ( APPROACH_1 "Yellow" )
		)
	)
)
SignalShapes ( 1
	SignalShape ( "test.s" "Test" SignalSubObjs ( 2
		SignalSubObj ( 0 "HEAD1" "Head" SigSubType ( SIGNAL_HEAD ) SigSubSType ( "TestHead" ) )
		SignalSubObj ( 1 "HEAD2" "Head" SigSubType ( SIGNAL_HEAD ) SigSubSType ( "TestSide" ) ) ) )
)
ScriptFiles ( ScriptFile ( sigscr.dat ) )
)";
    auto config = std::make_shared<formats::SignalConfig>(formats::parse_signal_config(config_text));
    check(config->ok(), "the two-head sigcfg: " + config->error);
    auto scripts = std::make_shared<formats::SignalScriptFile>(formats::compile_signal_scripts(test_scripts, config.get()));
    std::vector<formats::WorldObjectPlacement> signals;
    formats::WorldObjectPlacement placement{.kind = formats::WorldObjectKind::signal, .uid = 0, .shape_file = "test.s"};
    placement.signal_units.push_back({.sub_object = 0, .track_item = 0});
    placement.signal_units.push_back({.sub_object = 1, .track_item = 1});
    signals.push_back(placement);
    simulation::SignalSystem system(network, config, scripts, signals);
    system.set_dispatched(true);
    check(system.heads().size() == 2 && system.unit_count() == 1 && system.heads()[0].links.size() == 1 && system.heads()[1].links.size() == 1,
          "one unit of two heads, one link each");
    if (system.heads().size() != 2 || system.unit_count() != 1) return;
    {
        auto head = system.heads()[0];
        head.draw_state = 0.0f;
        const bool no_dark = simulation::head_dark(head);
        head.draw_state = 1.0f;
        check(no_dark && !simulation::head_dark(head), "a draw state without lights (\"No\") dark, one with a light not");
    }

    // The side way set: CLEAR_2, which only the main way's head has, goes
    // to the side head as APPROACH_1.
    check(network.throw_junction(2, 1), "the junction set to the side way");
    system.update({}, simulation::train_step);
    system.hold_aspect(0, SignalAspect::clear_2, true);
    const auto& main = system.heads()[0];
    const auto& side = system.heads()[1];
    check(side.aspect() == SignalAspect::approach_1 && side.draw_state == 1.0f && !simulation::head_dark(side),
          "the side way set: its head shows APPROACH_1, the nearest it has to CLEAR_2");
    check(main.draw_state < 0.0f && simulation::head_dark(main), "the main way's head dark, not green");
    check(system.unit_aspect(0) == SignalAspect::approach_1, "the unit's aspect is the one shown");

    // The main way set: its own head takes CLEAR_2.
    check(network.throw_junction(2, 0), "the junction set to the main way");
    system.update({}, simulation::train_step);
    system.hold_aspect(0, SignalAspect::clear_2, true);
    check(system.heads()[0].aspect() == SignalAspect::clear_2 && system.heads()[0].draw_state == 2.0f && system.heads()[1].draw_state < 0.0f,
          "the main way set: its head green, the side head dark");
}

// Two masts on a straight track along +z, 37 m apart, each with heads of
// both ways at one place, as Uspensk's depot signals stand: the white
// marker of the other way (way 0, items 0-1 and 4-5) first in TrItemRefs,
// then the shunting signal (way 1, items 2-3 and 6-7). The first mast at
// 600 m, the second at 637 m.
std::unique_ptr<simulation::TrackNetwork> two_way_track() {
    std::string placements;
    for (int i = 0; i < 3; ++i) placements += "1 0 0 0 0 1 1 00 0 0 0 0 " + std::to_string(i * 500.0) + " 0 0 0 ";
    std::string refs, items;
    for (int i = 0; i < 8; ++i) {
        const std::string at = i < 4 ? "600" : "637";
        const std::string way = i % 4 < 2 ? "0" : "1";
        refs += "TrItemRef ( " + std::to_string(i) + " ) ";
        items += "SignalItem ( TrItemId ( " + std::to_string(i) + " ) TrItemSData ( " + at + " 00000002 ) TrItemRData ( 0 0 " + at +
                 " 0 0 ) TrSignalType ( 00000000 " + way + " 0 TestHead ) )\n";
    }
    const std::string database = "SIMISA@@@@@@@@@@JINX0T0t______\nTrackDB ( Serial ( 1 ) TrackNodes ( 3\n"
                                 "TrackNode ( 1 TrVectorNode ( TrVectorSections ( 3 " + placements + ") TrItemRefs ( 8 " + refs +
                                 ") ) TrPins ( 1 1 TrPin ( 2 1 ) TrPin ( 3 1 ) ) )\n"
                                 "TrackNode ( 2 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 TrPin ( 1 1 ) ) )\n"
                                 "TrackNode ( 3 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 TrPin ( 1 0 ) ) )\n"
                                 ") TrItemTable ( 8\n" + items + ") )\n";
    const std::string sections = "SIMISA@@@@@@@@@@JINX0T0t______\nTrackSections ( 1\n"
                                 "    TrackSection ( 1 SectionSize ( 1.5 500 ) )\n)\nTrackShapes ( 0 )\n";
    auto library = formats::parse_track_sections(sections);
    auto db = formats::parse_track_database(database);
    if (!library.ok() || !db.ok()) return nullptr;
    return std::make_unique<simulation::TrackNetwork>(std::move(db), std::move(library));
}

formats::RouteSignalUnit route_unit(const double z, const std::string& name) {
    return {.position = {.tile_x = 0, .tile_z = 0, .x = 0.0, .y = 0.0, .z = z}, .items = 2, .name = name};
}

// The signals' names (2026-12-13, testers on Uspensk: М26 shown at М28's
// mast, М28 at М30's). rts_server.exe's objects are a place and a way; the
// second way's object of a mast is kept 20 m along the track (from the
// first 5 m step within 2.6 m of it), and the route database's SignalUnit
// stands there. Matched by the TDB items' own places and else the nearest
// item, such a name went to the next mast, nearer than its own.
void test_signal_names() {
    auto network = two_way_track();
    check(network != nullptr, "the two masts' track builds");
    if (!network) return;
    const auto objects = simulation::rts_signal_objects(network->database());
    check(objects.size() == 4 && objects[0].items == std::vector<std::uint32_t>{0, 1} && !objects[0].moved &&
              objects[1].items == std::vector<std::uint32_t>{2, 3} && objects[1].moved && objects[2].items == std::vector<std::uint32_t>{4, 5} &&
              !objects[2].moved && objects[3].items == std::vector<std::uint32_t>{6, 7} && objects[3].moved,
          "an object per place and way, the second way's moved");
    if (objects.size() != 4) return;
    std::vector<std::optional<simulation::TrackPoint>> places(objects.size());
    for (std::size_t o = 0; o < objects.size(); ++o) places[o] = simulation::rts_object_place(*network, objects[o], network.get());
    const auto z_of = [&](const std::size_t o) { return places[o] ? places[o]->z : -1.0; };
    check(std::abs(z_of(0) - 600.0) < 0.01 && std::abs(z_of(1) - 620.0) < 0.01 && std::abs(z_of(2) - 637.0) < 0.01 &&
              std::abs(z_of(3) - 655.0) < 0.01,
          "places: 600, moved 620; 637, moved from the 635 m step to 655");
    const auto moved_first = simulation::rts_moved_track_place(*network, objects[1].node, network->database().items[objects[1].items.front()], network.get());
    const auto moved_second = simulation::rts_moved_track_place(*network, objects[3].node, network->database().items[objects[3].items.front()], network.get());
    check(moved_first && moved_first->node == objects[1].node && std::abs(moved_first->offset - 620.0) < 0.01 &&
              moved_second && moved_second->node == objects[3].node && std::abs(moved_second->offset - 655.0) < 0.01,
          "moved signal positions retain the exact TrackTraveller node and offset");

    // The file as rts_server.exe writes it: a unit per object, in order,
    // the shunting signals named.
    formats::RouteDatabase database;
    database.signal_units = {route_unit(600.0, ""), route_unit(620.0, "М26"), route_unit(637.0, ""), route_unit(655.0, "М28")};

    // The old rule (formats::match_signal_units, path-check's statistics
    // now): neither name at its place, М26 takes the second mast's item 17 m
    // off, М28 the next one there; the first mast has none.
    const auto old = formats::match_signal_units(network->database(), database);
    check(old.contains(4) && old.at(4) == 1 && old.contains(5) && old.at(5) == 3 && !old.contains(2) && !old.contains(3),
          "the old rule: М26 and М28 both on the second mast");

    const auto records = simulation::rts_signal_records(objects, places, database);
    check(records == std::vector<std::int32_t>{0, 1, 2, 3}, "0x449C68: each unit on the object of its index, standing at its place");
    const auto named = simulation::rts_signal_name_items(*network, database, network.get());
    check(named.size() == 4 && named[0].empty() && named[1] == std::vector<std::uint32_t>{2, 3} && named[2].empty() &&
              named[3] == std::vector<std::uint32_t>{6, 7},
          "М26 on the first mast's shunting signal, М28 on the second's");
    const auto names = simulation::rts_signal_names(*network, database, network.get());
    check(names.size() == 4 && names.at(2) == "М26" && names.at(3) == "М26" && names.at(6) == "М28" && names.at(7) == "М28",
          "the names by item: every item of the object");

    // A unit standing a little off the computed place (under 3 m) keeps its
    // object; one 25 m off gets none, never the neighbour's.
    {
        auto off = database;
        off.signal_units[3].position.z = 656.0;
        const auto off_records = simulation::rts_signal_records(objects, places, off);
        const auto off_named = simulation::rts_signal_name_items(*network, off, network.get());
        check(off_records[3] == -1 && off_named.size() == 4 && off_named[3] == std::vector<std::uint32_t>{6, 7},
              "1 m off: not RTS's match, openRTS's within 3 m");
        off.signal_units[3].position.z = 680.0;
        const auto far_named = simulation::rts_signal_name_items(*network, off, network.get());
        check(far_named.size() == 4 && far_named[3].empty() && far_named[1] == std::vector<std::uint32_t>{2, 3}, "25 m off: no object");
    }

    // The world's two masts, their shunting heads first as on Uspensk: the
    // server's units are these objects, and each mast's name its own.
    auto config = std::make_shared<formats::SignalConfig>(formats::parse_signal_config(test_config));
    auto scripts = std::make_shared<formats::SignalScriptFile>(formats::compile_signal_scripts(test_scripts, config.get()));
    std::vector<formats::WorldObjectPlacement> signals;
    for (std::uint32_t mast = 0; mast < 2; ++mast) {
        formats::WorldObjectPlacement placement{.kind = formats::WorldObjectKind::signal, .uid = mast, .shape_file = "test.s"};
        for (const std::uint32_t k : {2u, 3u, 0u, 1u}) placement.signal_units.push_back({.sub_object = 0, .track_item = mast * 4 + k});
        signals.push_back(placement);
    }
    simulation::SignalSystem system(*network, config, scripts, signals);
    system.set_dispatched(true);
    const auto unit_z = [&](const std::uint32_t u) {
        const auto at = system.unit_places(u);
        return at.empty() ? -1.0 : at.front().z;
    };
    check(system.unit_count() == 4 && system.unit_items(1) == std::vector<std::uint32_t>{2, 3} &&
              system.unit_items(3) == std::vector<std::uint32_t>{6, 7} && std::abs(unit_z(1) - 620.0) < 0.01 && std::abs(unit_z(3) - 655.0) < 0.01,
          "the server's units are rts_signal_objects', the moved ones at their place");
    check(simulation::signal_object_name(system, 0, names) == "М26" && simulation::signal_object_name(system, 1, names) == "М28",
          "each mast named by its own heads");
    auto both = names;
    both[0] = "Н";
    check(simulation::signal_object_name(system, 0, both) == "М26 / Н", "a mast named both ways: both names");
}

// Uspensk (content, when installed): the depot of Успенская-II, where М26
// showed at М28's mast and М28 at М30's, and Озёрное-II's М3, a mast with
// the other way's white marker on it (testers 2026-12-13). Each name on the
// shunting signal of its own mast, as rts_server.exe's console shows them.
// The lights a head shows (simulation::head_lights): its draw state's lights
// by their LightsTab colours, top first, flashing kept; "No Light" left out.
// What the driver's hints name a signal by (testers 2026-12-19: an entry
// signal's CLEAR_2 drawn as a flashing yellow was named green).
const std::string lights_config = R"(SIMISA@@@@@@@@@@JINX0G0t______
LightsTab ( 5
	LightsTabEntry ( "Red Light" colour ( 255 255 20 28 ) )
	LightsTabEntry ( "Yellow Light" colour ( 255 255 142 13 ) )
	LightsTabEntry ( "Green Light" colour ( 255 0 255 130 ) )
	LightsTabEntry ( "Route Light" colour ( 255 255 215 183 ) )
	LightsTabEntry ( "No Light" colour ( 0 0 0 0 ) )
)
SignalTypes ( 2
	SignalType ( "Entry"
		SignalFnType ( NORMAL )
		SignalLights ( 4
			SignalLight ( 0 "Yellow Light" Position ( 0 3 0 ) Radius ( 0.1 ) )
			SignalLight ( 1 "Green Light" Position ( 0 2.7 0 ) Radius ( 0.1 ) )
			SignalLight ( 2 "Red Light" Position ( 0 2.4 0 ) Radius ( 0.1 ) )
			SignalLight ( 3 "Yellow Light" Position ( 0 2.1 0 ) Radius ( 0.1 ) )
		)
		SignalDrawStates ( 4
			SignalDrawState ( 0 "Red" DrawLights ( 1 DrawLight ( 2 ) ) )
			SignalDrawState ( 1 "TwoYellow" DrawLights ( 2 DrawLight ( 3 ) DrawLight ( 0 ) ) )
			SignalDrawState ( 2 "Green" DrawLights ( 1 DrawLight ( 1 ) ) )
			SignalDrawState ( 3 "Yellow F" DrawLights ( 1 DrawLight ( 0 SignalFlags ( FLASHING ) ) ) )
		)
		SignalAspects ( 3
			SignalAspect ( STOP "Red" )
			SignalAspect ( APPROACH_1 "TwoYellow" )
			SignalAspect ( CLEAR_2 "Yellow F" )
		)
		SignalNumClearAhead ( 2 )
	)
	SignalType ( "Marker"
		SignalFnType ( NORMAL )
		SignalLights ( 1 SignalLight ( 0 "No Light" Position ( 0 -1 0 ) Radius ( 0.01 ) ) )
		SignalDrawStates ( 1 SignalDrawState ( 0 "Red" DrawLights ( 1 DrawLight ( 0 ) ) ) )
		SignalAspects ( 1 SignalAspect ( STOP_AND_PROCEED "Red" ) )
	)
)
)";

void test_head_lights() {
    using simulation::LightColour;
    check(simulation::light_colour({255, 255, 20, 28}) == LightColour::red, "light colour: red");
    check(simulation::light_colour({255, 255, 142, 13}) == LightColour::yellow && simulation::light_colour({255, 255, 220, 0}) == LightColour::yellow,
          "light colour: the yellows");
    check(simulation::light_colour({255, 0, 255, 130}) == LightColour::green && simulation::light_colour({255, 60, 255, 60}) == LightColour::green,
          "light colour: the greens");
    check(simulation::light_colour({255, 255, 215, 183}) == LightColour::white && simulation::light_colour({255, 215, 243, 255}) == LightColour::white,
          "light colour: a route light and a white are white");
    check(simulation::light_colour({255, 31, 117, 254}) == LightColour::blue, "light colour: blue");
    check(!simulation::light_colour({0, 0, 0, 0}) && !simulation::light_colour({255, 0, 0, 0}), "light colour: No Light and Black Light light nothing");

    const auto config = formats::parse_signal_config(lights_config);
    check(config.ok(), "lights sigcfg: " + config.error);
    const auto* entry = config.find_type("Entry");
    const auto* marker = config.find_type("Marker");
    check(entry && marker, "lights sigcfg: its types");
    if (!entry || !marker) return;
    simulation::SignalHead head;
    head.type = entry;
    head.draw_state = 3.0f; // CLEAR_2 drawn as a flashing yellow
    auto lights = simulation::head_lights(head, config);
    check(lights.size() == 1 && lights[0].colour == LightColour::yellow && lights[0].flashing, "CLEAR_2: one yellow, flashing");
    head.draw_state = 1.0f; // two yellows, listed bottom first
    lights = simulation::head_lights(head, config);
    check(lights.size() == 2 && lights[0].colour == LightColour::yellow && lights[1].colour == LightColour::yellow && !lights[0].flashing
              && lights[0].height > lights[1].height,
          "two yellows, top first");
    head.draw_state = 2.0f;
    lights = simulation::head_lights(head, config);
    check(lights.size() == 1 && lights[0].colour == LightColour::green && !lights[0].flashing, "green");
    head.draw_state = -1.0f;
    check(simulation::head_lights(head, config).empty(), "no draw state: no lights");
    head.type = marker;
    head.draw_state = 0.0f;
    check(simulation::head_lights(head, config).empty(), "an invisible marker's No Light: no lights");
}

// The test install's entry signals (Novokuznetsk's T_Head_YB_RW): CLEAR_2
// is a flashing yellow.
void test_route_lights(const std::filesystem::path& root) {
    if (!std::filesystem::is_directory(root / "ROUTES" / "Novokuznetsk")) {
        std::cout << "Novokuznetsk not installed: its signal lights not checked\n";
        return;
    }
    core::Vfs vfs;
    core::mount_installation(vfs, root, core::load_installation_config(root));
    vfs.build_index();
    const auto path = core::VirtualPath::parse("ROUTES/Novokuznetsk/sigcfg.dat");
    const auto bytes = path ? vfs.read(*path) : std::nullopt;
    check(bytes.has_value(), "Novokuznetsk's sigcfg reads");
    if (!bytes) return;
    const auto config = formats::parse_signal_config(*bytes);
    const auto* type = config.find_type("T_Head_YB_RW");
    check(type != nullptr, "Novokuznetsk: T_Head_YB_RW");
    if (!type) return;
    int clear = -1;
    for (const auto& aspect : type->aspects)
        if (aspect.aspect == SignalAspect::clear_2) clear = aspect.draw_state_index;
    simulation::SignalHead head;
    head.type = type;
    head.draw_state = static_cast<float>(clear);
    const auto lights = simulation::head_lights(head, config);
    check(clear >= 0 && lights.size() == 1 && lights[0].colour == simulation::LightColour::yellow && lights[0].flashing,
          "Novokuznetsk: T_Head_YB_RW's CLEAR_2 is a flashing yellow");
}

void test_uspensk_names(const std::filesystem::path& root) {
    if (!std::filesystem::is_directory(root / "ROUTES" / "Uspensk_RTS")) {
        std::cout << "Uspensk_RTS not installed: its signal names not checked\n";
        return;
    }
    core::Vfs vfs;
    core::mount_installation(vfs, root, core::load_installation_config(root));
    vfs.build_index();
    const auto route = core::VirtualPath::parse("ROUTES/Uspensk_RTS");
    std::string error;
    auto network = route ? simulation::TrackNetwork::load(vfs, *route, &error) : nullptr;
    check(network != nullptr, "Uspensk's track loads: " + error);
    if (!network) return;
    const auto database = formats::load_route_database(vfs, *route);
    check(database.ok() && !database.signal_units.empty(), "Uspensk's route database: " + database.error);
    const auto named = simulation::rts_signal_name_items(*network, database, network.get());
    std::size_t names = 0, found = 0;
    for (std::size_t u = 0; u < database.signal_units.size(); ++u) {
        if (database.signal_units[u].name.empty()) continue;
        ++names;
        if (u < named.size() && !named[u].empty()) ++found;
    }
    std::cout << "Uspensk: " << found << " of " << names << " named signal units on their signal objects\n";
    check(names > 0 && found * 100 >= names * 98, "Uspensk: the named units on their objects");
    // The unit (tile, its Position's x and z) and where its object's first
    // item stands (x, z, its way).
    struct Expected {
        const char* name;
        int tile_x, tile_z;
        double unit_x, unit_z, x, z;
        std::uint32_t way;
    };
    const Expected expected[] = {
        {"М24", -4678, 15582, 1006.5888, -417.0586, 1010.85, -436.208, 1},
        {"М26", -4678, 15582, 1006.5688, -367.0586, 1010.85, -386.3008, 1},
        {"М28", -4678, 15582, 1023.0437, -352.6370, 1023.05, -372.018, 1},
        {"М3", -4683, 15558, 861.8759, -970.1282, 852.4747, -990.306, 1},
    };
    const auto& items = network->database().items;
    for (const auto& e : expected) {
        bool on_its_own = false;
        for (std::size_t u = 0; u < database.signal_units.size(); ++u) {
            const auto& unit = database.signal_units[u];
            if (unit.name != e.name || unit.position.tile_x != e.tile_x || unit.position.tile_z != e.tile_z ||
                std::abs(unit.position.x - e.unit_x) > 0.01 || std::abs(unit.position.z - e.unit_z) > 0.01)
                continue;
            if (u < named.size() && !named[u].empty() && named[u].front() < items.size()) {
                const auto& item = items[named[u].front()];
                on_its_own = item.tile_x == e.tile_x && item.tile_z == e.tile_z && std::abs(item.x - e.x) < 0.1 && std::abs(item.z - e.z) < 0.1 &&
                             item.signal_direction == e.way;
            }
            break;
        }
        check(on_its_own, std::string("Uspensk: ") + e.name + " on its own mast's shunting signal");
    }
}

} // namespace

int main(int argc, char* argv[]) {
    test_signal_block_system();
    test_compiler();
    test_system();
    test_other_train();
    test_modes();
    test_dispatched();
    test_hold_on_the_set_way();
    test_signal_names();
    test_head_lights();
    // With an installation (openrts.content.signal_names): Uspensk's names,
    // Novokuznetsk's entry signal lights.
    if (argc > 1) test_uspensk_names(argv[1]);
    if (argc > 1) test_route_lights(argv[1]);
    if (failures == 0) std::cout << "signal tests passed\n";
    return failures == 0 ? 0 : 1;
}
