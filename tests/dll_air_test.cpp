// Trains with legacy DLLs under the realistic air (docs/train.md, "Realistic
// air with DLL locomotives"): the DLL controller on outputs made here, no DLL
// run. As RTS the train keeps RTS's air; with the DLL's valve the pipe
// follows its УР and its fast vent is an emergency; with openRTS's valve over
// Brakes.dll the cab's 395 handle (BR_395ID1) works the pipe. Brakes.dll's
// parameters are read from the .eng.
#include <cmath>
#include <iostream>
#include <memory>
#include <string>

#include <openrts/formats/rolling_stock.hpp>
#include <openrts/simulation/train.hpp>
#include <openrts/trainplugin/legacy_consist.hpp>

namespace {

using namespace openrts;

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

const std::string common = R"(
    Size ( 3m 4m 20m )
    WheelRadius ( 0.6m )
    NumWheels ( 4 )
    Coupling ( Type ( Automatic ) Spring ( Stiffness ( 1e6 1e6 ) Damping ( 1e6 1e6 ) Break ( 1e7 1e7 ) r0 ( 0.1m 0.1m ) ) )
    Friction ( 1000 1 0 0 1 )
    Adheasion ( 0.2 0.3 2 0 )
    BrakeEquipmentType ( "Triple_valve, Auxilary_reservoir" )
    BrakeSystemType ( "Air_single_pipe" )
    MaxBrakeForce ( 100kN )
    TripleValveRatio ( 2.5 )
    MaxReleaseRate ( 20 )
    MaxApplicationRate ( 30 )
    MaxAuxilaryChargingRate ( 2 )
    BrakeCylinderPressureForMaxBrakeBrakeForce ( 55 )
)";

const std::string engine_text = "Wagon ( loco\n Type ( Engine )\n Mass ( 100t )\n" + common + R"()
Engine ( loco
    Type ( Electric )
    MaxPower ( 3000kW )
    MaxForce ( 300kN )
    AirBrakesMainResVolume ( 1000 )
)
EngExtended (
    AuxLibraries (
        AuxLibrary (
            AuxLibraryName ( "BRAKES" )
            AuxLibraryModule ( "../mdd_Libraries/Brakes/Brakes.dll" )
            AuxLibraryParameters ( 10
                BR_395ID1 ( 2 )
                BR_MANU1 ( 3 )
                BR_ZARPRESS ( 5.0 )
                BR_367ID1 ( 4 )
                BR_367OPPOL ( 1 )
                BR_RAZID1 ( 5 )
                BR_RAZOBSHK ( 1 )
            )
        )
    )
))";

const std::string wagon_text = "Wagon ( car\n Type ( Carriage )\n Mass ( 50t )\n" + common + ")";

struct Rig {
    formats::WagonDefinition engine = formats::parse_wagon(engine_text);
    formats::WagonDefinition wagon = formats::parse_wagon(wagon_text);
    std::shared_ptr<trainplugin::LegacyConsist::Outputs> outputs = std::make_shared<trainplugin::LegacyConsist::Outputs>();
    std::shared_ptr<trainplugin::DllAirSetting> air = std::make_shared<trainplugin::DllAirSetting>();
    std::unique_ptr<simulation::TrackNetwork> network = simulation::straight_test_track(2000.0);
    std::unique_ptr<simulation::Train> train;

    explicit Rig(const trainplugin::DllAir mode, trainplugin::LegacyConsist::CompressorCodes codes = {},
                 trainplugin::BrakeCabControls controls = {}) {
        std::vector<simulation::CarSetup> setups{{.definition = &engine}};
        for (int i = 0; i < 6; ++i) setups.push_back({.definition = &wagon});
        simulation::TrainSettings settings;
        settings.brake_model = simulation::BrakeModel::realistic;
        train = std::make_unique<simulation::Train>(setups, settings);
        std::string error;
        check(train->place(*network, 1, 1000.0, true, &error), "placed: " + error);
        outputs->valid = true;
        outputs->cars.resize(setups.size());
        auto& cab = outputs->cars[0];
        cab.has_engine = true;
        cab.loco_flags = 1; // the cab driven
        cab.switches.resize(8);
        cab.switches[2].state = 1; // the 395 in II
        cab.switches[4].state = 1; // the 367 in its operating state
        cab.switches[5].state = 1; // the separating cock open
        cab.engine.equalising = 5.0f;
        air->mode = mode;
        train->set_module(0, trainplugin::make_legacy_controller(outputs, 0, air, std::move(controls), {}, -1, std::move(codes)));
    }
    auto& cab() { return outputs->cars[0]; }
    void run(const double seconds) {
        for (int k = 0; k < static_cast<int>(seconds / simulation::train_step); ++k) train->step();
    }
    [[nodiscard]] float least_wagon_cylinder() const {
        float least = 99.0f;
        for (std::size_t k = 1; k < train->cars().size(); ++k) least = (std::min)(least, train->cars()[k].cylinder);
        return least;
    }
    [[nodiscard]] float most_cylinder() const {
        float most = 0.0f;
        for (const auto& c : train->cars()) most = (std::max)(most, c.cylinder);
        return most;
    }
};

} // namespace

int main() {
    // The compressors' sound files of the installed stock (2026-12-05): the
    // ЧС2's MK as a word, komp / comp as words; not a word ending or starting
    // with them.
    {
        for (const char* name : {"MK.wav", "mk1.wav", "mk_x.wav", "mdd_CHS2_MK.wav", "mdd_CHS2_x-MK.wav", "kompr.wav", "x_kompressor.wav",
                                 "chme2_kompresor.wav", "vl82m_compr3kv.wav", "comp.wav", "komp.wav", "chs2t_komp.wav",
                                 "tsrsound-chs6-comp.wav", "tsrsound_chs4-x_komp2.wav", "SOUND/x-mk.wav", "..\\SOUND\\Komp.WAV",
                                 "x-vl10-kt6.wav", "vl10-kt6.wav", "r_pk35.wav", "r_x-pk35.wav"})
            check(trainplugin::compressor_sound_file(name), std::string("a compressor's sound: ") + name);
        for (const char* name : {"tmk.wav", "mkv.wav", "kompas.wav", "compensator.wav", "x_mkx.wav", "comparator.wav", "pk.wav", "kt.wav",
                                 "kts6.wav", "tsrsound-chs7-shipenie2.wav"})
            check(!trainplugin::compressor_sound_file(name), std::string("not a compressor's sound: ") + name);
    }
    // A DLL's compressor by its sound codes, up to the main reservoir's
    // safety valve (2026-12-05: the ЧС4з's DLL stops its compressor at
    // 10.0 atm, over the .eng's cut-out + 1, where openRTS held it).
    {
        const auto mr = [](Rig& rig) { return rig.train->cars().front().main_reservoir; };
        const auto start = [](Rig& rig, const float atm) {
            const auto& s = rig.train->cars().front();
            rig.train->set_air(0, {.pipe = s.pipe, .charging_pipe = s.charging_pipe, .cylinder = s.cylinder, .auxiliary = s.auxiliary,
                                   .control = s.control, .main_reservoir = atm});
        };
        const auto sound = [](Rig& rig, const std::uint16_t code) {
            rig.cab().sound_ext = {code};
            rig.run(0.5);
            rig.cab().sound_ext.clear();
        };
        const auto charge_to = [&](Rig& rig, const float atm) {
            for (int k = 0; k < 4000 && mr(rig) < atm; ++k) rig.run(0.5);
        };
        // No codes of its scripts: its 12 runs it to 1 atm over the .eng's
        // cut-out (9.0 here) and at most 10 atm.
        {
            Rig rig(trainplugin::DllAir::dll_valve);
            start(rig, 9.5f);
            sound(rig, 12);
            charge_to(rig, 10.0f);
            rig.run(60.0);
            check(mr(rig) > 9.95f && mr(rig) < 10.05f, "dll compressor: its 12 charges to 10 atm (" + std::to_string(mr(rig)) + ")");
        }
        // Its scripts' 12 / 13 (the ЧС4з's): past 10 atm to its 13.
        {
            Rig rig(trainplugin::DllAir::dll_valve, {.on = {12}, .off = {13}});
            start(rig, 9.5f);
            sound(rig, 12);
            charge_to(rig, 10.1f);
            check(mr(rig) >= 10.1f, "dll compressor: its scripts' 12 charges past 10 atm (" + std::to_string(mr(rig)) + ")");
            sound(rig, 13);
            const float stopped = mr(rig);
            rig.run(60.0);
            check(mr(rig) <= stopped + 0.001f, "dll compressor: its 13 stops it (" + std::to_string(mr(rig)) + ")");
        }
        // Its scripts' 103 / 104 (the ЧС2's): its 12 is not the compressor;
        // without a 104 the safety valve holds it at 10.5 atm.
        {
            Rig rig(trainplugin::DllAir::dll_valve, {.on = {103}, .off = {104}});
            start(rig, 9.5f);
            sound(rig, 12);
            rig.run(60.0);
            check(mr(rig) < 9.51f, "dll compressor: a 12 not of its scripts runs nothing (" + std::to_string(mr(rig)) + ")");
            sound(rig, 103);
            charge_to(rig, 10.5f);
            rig.run(60.0);
            check(mr(rig) > 10.45f && mr(rig) < 10.55f, "dll compressor: its 103 charges to the safety valve, 10.5 atm (" +
                                                             std::to_string(mr(rig)) + ")");
            sound(rig, 104);
            const float stopped = mr(rig);
            rig.run(60.0);
            check(mr(rig) <= stopped + 0.001f, "dll compressor: its 104 stops it (" + std::to_string(mr(rig)) + ")");
        }
        // Its horn (8 / 9) and a blowdown button held take air from the main
        // reservoir, 1000 l here (2026-12-05: none did). Against the same
        // rig left alone; 8.5 atm, between the governor's 7.5 and 9.0.
        {
            trainplugin::BrakeCabControls controls;
            controls.blowdowns = {6};
            Rig quiet(trainplugin::DllAir::dll_valve, {}, controls);
            Rig used(trainplugin::DllAir::dll_valve, {}, controls);
            for (auto* r : {&quiet, &used}) start(*r, 8.5f);
            sound(used, 8);
            quiet.run(0.5);
            used.run(9.5);
            quiet.run(9.5);
            const float horn = mr(quiet) - mr(used);
            // 6 mm at 8.5 atm: 0.0393 m³·atm/s × 9.5 / 10 of 1 m³.
            check(horn > 0.3f && horn < 0.42f, "dll air use: its horn takes 0.3..0.42 atm in 10 s (" + std::to_string(horn) + ")");
            sound(used, 9);
            quiet.run(0.5);
            used.run(10.0);
            quiet.run(10.0);
            check(std::abs(mr(quiet) - mr(used) - horn) < 0.01f, "dll air use: its 9 stops the horn's (" +
                                                                    std::to_string(mr(quiet) - mr(used) - horn) + ")");
            const float before = mr(quiet) - mr(used);
            used.cab().switches[6].set_state = 1;
            used.run(2.0);
            used.cab().switches[6].set_state = 0;
            quiet.run(2.0);
            const float blown = mr(quiet) - mr(used) - before;
            // 24 mm: some 0.6 atm/s at 8.5 atm, less as it falls.
            check(blown > 0.9f && blown < 1.25f, "dll air use: a blowdown button held 2 s takes 0.9..1.25 atm (" + std::to_string(blown) + ")");
            // Below the governor's 7.5 atm now: let go, its compressor takes
            // the main reservoir back up.
            const float released = mr(used);
            used.run(5.0);
            check(released < 7.5f && mr(used) > released + 0.2f, "dll air use: let go, the compressor charges again (" +
                                                                     std::to_string(released) + " -> " + std::to_string(mr(used)) + ")");
        }
        // Not the cab driven: its horn's code takes no air there.
        {
            Rig quiet(trainplugin::DllAir::dll_valve), used(trainplugin::DllAir::dll_valve);
            for (auto* r : {&quiet, &used}) {
                r->cab().loco_flags = 0;
                start(*r, 8.5f);
            }
            sound(used, 8);
            quiet.run(0.5);
            used.run(5.0);
            quiet.run(5.0);
            check(std::abs(mr(quiet) - mr(used)) < 0.001f, "dll air use: a horn's code in a car not driven takes nothing");
        }
        // A pair of rates between two sections of its DLL (the ВЛ10's after a
        // hot start, its compressor off: -0.505 / +0.495) moves air, it does
        // not charge (2026-12-05: the ВЛ10 charged silently to the limit);
        // its +0.495 alone charges.
        for (const bool pair : {true, false}) {
            Rig rig(trainplugin::DllAir::dll_valve, {.peers = {1}});
            rig.outputs->cars[1].has_engine = true;
            rig.outputs->cars[1].engine.main_reservoir_rate = pair ? -0.505f : 0.0f;
            rig.cab().engine.main_reservoir_rate = 0.495f;
            start(rig, 8.5f);
            rig.run(20.0);
            if (pair) check(mr(rig) < 8.51f, "dll air: a pair of rates between its sections charges nothing (" + std::to_string(mr(rig)) + ")");
            else check(mr(rig) > 9.5f, "dll air: its DLL's rate alone charges (" + std::to_string(mr(rig)) + ")");
        }
    }
    // Brakes.dll's springs: the 254's and the КПТ's last positions by
    // BR_FLIPCABS; the air sounds' modes and TRANS_SOUND read.
    {
        trainplugin::BrakesParameters p;
        p.cabs.resize(2);
        p.cabs[0].independent = 7;
        p.cabs[0].controller = 9;
        p.cabs[1].independent = 17;
        auto springs = trainplugin::brake_springs(p);
        check(springs.size() == 3 && springs[0].id == 7 && springs[0].from == 5 && springs[0].to == 4 && springs[0].direction == 1
                  && springs[1].id == 9 && springs[1].from == 6 && springs[1].to == 5 && springs[2].id == 17,
              "BR_FLIPCABS 0: the 254 from 5 to 4, the КПТ from 6 to 5 (key up), every cab");
        p.flipped = true;
        springs = trainplugin::brake_springs(p);
        check(springs.size() == 3 && springs[0].from == 0 && springs[0].to == 1 && springs[0].direction == -1,
              "BR_FLIPCABS 1: from 0 to 1 (key down)");
        auto text = engine_text;
        text.replace(text.find("BR_RAZOBSHK ( 1 )"), 17, "BR_RAZOBSHK ( 1 ) BR_130MODE ( 1 ) TRANS_SOUND ( 1 )");
        const auto engine = formats::parse_wagon(text);
        const auto read = engine.engine ? trainplugin::brakes_parameters(*engine.engine) : trainplugin::BrakesParameters{};
        check(read.sounds_130 && !read.sounds_224 && read.trans_sound && read.understood(), "BR_130MODE and TRANS_SOUND read");
    }
    // Brakes.dll's parameters.
    {
        const auto engine = formats::parse_wagon(engine_text);
        check(engine.ok() && engine.engine, "the engine parses");
        if (engine.engine) {
            const auto& lib = engine.engine->brakes_library;
            check(lib.present && lib.valve == 2 && lib.equalising_gauge == 3 && std::abs(lib.charging - 5.0f) < 1e-4f,
                  "Brakes.dll's BR_395ID1, BR_MANU1, BR_ZARPRESS");
            check(lib.block == 4 && lib.block_operating == 1 && lib.separating == 5, "BR_367ID1 / BR_367OPPOL, BR_RAZID1 with BR_RAZOBSHK");
        }
    }

    // The КЛУБ's power switches as Brakes.dll reads them (0x4015A4): a
    // missing KLUB_PIT<n> is no switch and counts as on; a name given twice,
    // the first. The ВЛ10У-053 gives KLUB_PIT2 twice and no KLUB_PIT1; the
    // ЧС7 KLUB_PIT1 four times for KLUB_PCOUNT 4.
    {
        const auto with = [](const std::string& power) {
            const auto text = "Wagon ( loco\n Type ( Engine )\n Mass ( 100t )\n" + common + R"()
Engine ( loco Type ( Electric ) MaxPower ( 3000kW ) MaxForce ( 300kN ) )
EngExtended ( AuxLibraries ( AuxLibrary (
    AuxLibraryName ( "BRAKES" )
    AuxLibraryModule ( "../mdd_Libraries/Brakes/Brakes.dll" )
    AuxLibraryParameters ( 4 PB_SETUP ( 2 ) )" + power + R"( )
) ) ))";
            const auto engine = formats::parse_wagon(text);
            return engine.engine ? trainplugin::klub_parameters(*engine.engine).power : std::vector<std::int32_t>{99};
        };
        check(with(" KLUB_PCOUNT ( 2 ) KLUB_PIT2 ( 201 ) KLUB_PIT2 ( 202 )") == std::vector<std::int32_t>{201},
              "ВЛ10У: KLUB_PIT1 missing (on), KLUB_PIT2 the first given");
        check(with(" KLUB_PCOUNT ( 4 ) KLUB_PIT1 ( 104 ) KLUB_PIT1 ( 93 ) KLUB_PIT1 ( 94 ) KLUB_PIT1 ( 54 )") == std::vector<std::int32_t>{104},
              "ЧС7: KLUB_PIT1 the first given, 2 .. 4 missing (on)");
        check(with(" KLUB_PCOUNT ( 2 ) KLUB_PIT1 ( 58 ) KLUB_PIT2 ( 59 )") == (std::vector<std::int32_t>{58, 59}), "ЭД9М: both given");
        // The assistant's ALSN lamps, KLUB_B1POM1 .. KLUB_B8POM1 (the ЧС7's
        // 190 .. 197): until 2026-11-19 none was read, so openRTS's КЛУБ never
        // lit them and Brakes.dll's last stayed on.
        const auto text = "Wagon ( loco\n Type ( Engine )\n Mass ( 100t )\n" + common + R"()
Engine ( loco Type ( Electric ) MaxPower ( 3000kW ) MaxForce ( 300kN ) )
EngExtended ( AuxLibraries ( AuxLibrary (
    AuxLibraryName ( "BRAKES" )
    AuxLibraryModule ( "../mdd_Libraries/Brakes/Brakes.dll" )
    AuxLibraryParameters ( 9 PB_SETUP ( 7 ) KLUB_B1POM1 ( 190 ) KLUB_B2POM1 ( 191 ) KLUB_B3POM1 ( 192 ) KLUB_B4POM1 ( 193 )
        KLUB_B5POM1 ( 194 ) KLUB_B6POM1 ( 195 ) KLUB_B7POM1 ( 196 ) KLUB_B8POM1 ( 197 ) )
) ) ))";
        const auto engine = formats::parse_wagon(text);
        const auto lamps = engine.engine ? trainplugin::klub_parameters(*engine.engine).cabs[0].lamps
                                         : decltype(trainplugin::KlubCabParameters::lamps){};
        bool all = true;
        for (std::size_t k = 0; k < lamps.size(); ++k) all = all && lamps[k] == static_cast<std::int32_t>(190 + k);
        check(all, "ЧС7: KLUB_B1POM1 .. KLUB_B8POM1 read as the lamps 190 .. 197");
    }

    // Two cabs (the ЭП2К-025's ids): each cab's KLUB_*<n> and PB_*<n>, and
    // the working one by its 367 in BR_367OPPOL (as Brakes.dll's КЛУБ finds it).
    {
        const auto text = "Wagon ( loco\n Type ( Engine )\n Mass ( 100t )\n" + common + R"()
Engine ( loco Type ( Electric ) MaxPower ( 3000kW ) MaxForce ( 300kN ) )
EngExtended ( AuxLibraries ( AuxLibrary (
    AuxLibraryName ( "BRAKES" )
    AuxLibraryModule ( "../mdd_Libraries/Brakes/Brakes.dll" )
    AuxLibraryParameters ( 14 PB_SETUP ( 7 ) BR_NUMCABS ( 2 ) BR_367OPPOL ( 2 ) BR_367ID1 ( 79 ) BR_367ID2 ( 78 )
        PB_EPKKEY1 ( 102 ) PB_EPKKEY2 ( 2 ) KLUB_DBIL1 ( 180 ) KLUB_DBIL2 ( 181 ) KLUB_BKID1 ( 402 ) KLUB_BKID2 ( 432 )
        KLUB_B1POM1 ( 98 ) KLUB_B1POM2 ( 106 ) PB_RB2 ( 37 ) )
) ) ))";
        const auto engine = formats::parse_wagon(text);
        const auto p = engine.engine ? trainplugin::klub_parameters(*engine.engine) : trainplugin::KlubParameters{};
        check(p.cabs.size() == 2, "ЭП2К: two cabs");
        if (p.cabs.size() == 2) {
            check(p.cabs[0].screen == 180 && p.cabs[1].screen == 181 && p.cabs[0].epk_key == 102 && p.cabs[1].epk_key == 2 &&
                      p.cabs[0].lamps[0] == 98 && p.cabs[1].lamps[0] == 106 && p.cabs[1].rb == 37 && p.cabs[0].rb == -1,
                  "ЭП2К: each cab's ids");
            const auto* k1 = p.cabs[0].key(402);
            const auto* k2 = p.cabs[1].key(432);
            check(k1 && k2 && k1->key == simulation::KlubKey::command && k2->key == simulation::KlubKey::command && !p.cabs[0].key(432),
                  "ЭП2К: each cab's keys");
            std::vector<dllhost::SwitchState> switches(200);
            check(p.working_cab(switches) == -1, "ЭП2К: no 367 at 2, no working cab");
            switches[78].state = 2;
            check(p.working_cab(switches) == 1, "ЭП2К: the second cab's 367 at 2, the second works");
        }
    }

    // EngineAxles ( count axle ... ) in EngExtended: each motor its own
    // axles (the ЭД9М's four, one axle each; until 2026-11-18 all read as
    // axle 1, the count), and a motor of two axles.
    {
        const auto motors = formats::parse_wagon("Wagon ( m\n Type ( Engine )\n Mass ( 64t )\n" + common + R"()
Engine ( m Type ( Electric ) MaxPower ( 900kW ) MaxForce ( 200kN ) )
EngExtended ( NumAxles ( 4 ) NumEngines ( 4 EngineAxles ( 1 0 ) EngineAxles ( 1 1 ) EngineAxles ( 1 2 ) EngineAxles ( 1 3 ) ) ))");
        const auto pairs = formats::parse_wagon("Wagon ( m\n Type ( Engine )\n Mass ( 64t )\n" + common + R"()
Engine ( m Type ( Electric ) MaxPower ( 900kW ) MaxForce ( 200kN ) )
EngExtended ( NumAxles ( 4 ) NumEngines ( 2 EngineAxles ( 2 0 1 ) EngineAxles ( 2 2 3 ) ) ))");
        using Axles = std::vector<std::vector<std::uint8_t>>;
        check(motors.engine && motors.engine->num_engines == 4 && motors.engine->engine_axles == Axles{{0}, {1}, {2}, {3}},
              "EngineAxles ( 1 0 ) .. ( 1 3 ): a motor on each axle");
        check(pairs.engine && pairs.engine->engine_axles == Axles{{0, 1}, {2, 3}}, "EngineAxles ( 2 0 1 ) ( 2 2 3 ): two axles each");
    }

    // As RTS: the DLL's valve is made for RTS's triple valve.
    {
        Rig rig(trainplugin::DllAir::rts);
        check(rig.train->brake_model() == simulation::BrakeModel::rts, "rts: the train keeps RTS's air");
    }

    // The DLL's valve: the pipe follows its УР; its fast vent is an emergency.
    {
        Rig rig(trainplugin::DllAir::dll_valve);
        check(rig.train->brake_model() == simulation::BrakeModel::realistic, "dll: the realistic air runs");
        rig.run(240.0);
        check(std::abs(rig.train->cars().back().pipe - 5.0f) < 0.15f, "dll: the pipe charged to the DLL's УР (" +
                                                                         std::to_string(rig.train->cars().back().pipe) + ")");
        check(rig.most_cylinder() < 0.05f, "dll: released");
        rig.cab().engine.equalising = 4.5f; // a step
        rig.run(25.0);
        check(rig.least_wagon_cylinder() > 0.3f, "dll: a 0.5 step of its УР brakes every wagon (" +
                                                     std::to_string(rig.least_wagon_cylinder()) + ")");
        rig.cab().engine.equalising = 5.0f;
        rig.run(120.0);
        check(rig.most_cylinder() < 0.05f, "dll: released after its УР is back");
        rig.cab().engine.train_pipe_rate = -1.2f; // its VI or ЭПК
        rig.run(10.0);
        check(rig.train->cars().back().cylinder > 2.0f, "dll: its fast vent brakes the whole train in emergency");
        check(rig.train->cars().front().main_reservoir > 6.0f, "dll: the compressor keeps the main reservoir");
        // Its УР reaches the pipe through the cab's cocks, as openRTS's
        // valve: the separating cock shut, the pipe stays vented (testers
        // 2026-11-18: a cab changed, both cocks shut, the pipe charged).
        rig.cab().engine.train_pipe_rate = 0.0f;
        rig.cab().switches[5].state = 0;
        rig.run(30.0);
        auto* asked = rig.train->demands_of(0);
        check(asked && asked->equalising < 0.0f && rig.train->cars().back().pipe < 0.5f,
              "dll: the separating cock shut: its УР does not charge the pipe (" + std::to_string(rig.train->cars().back().pipe) + ")");
        rig.cab().switches[5].state = 1;
        rig.run(120.0);
        check(rig.train->cars().back().pipe > 4.5f, "dll: open, the pipe charges to its УР (" + std::to_string(rig.train->cars().back().pipe) + ")");
    }

    // openRTS's valve on Brakes.dll's handle (switch 2: states I..VI).
    {
        Rig rig(trainplugin::DllAir::own_valve);
        rig.cab().engine.equalising = 4.2f; // what the DLL keeps for itself: not used
        rig.run(240.0);
        const auto* asked = rig.train->demands_of(0);
        check(asked && std::abs(asked->equalising - 5.0f) < 0.05f, "own: II charges the УР to BR_ZARPRESS");
        check(std::abs(rig.train->cars().back().pipe - 5.0f) < 0.15f, "own: the pipe follows it");
        rig.cab().switches[2].state = 5; // V
        rig.run(3.0);
        rig.cab().switches[2].state = 3; // IV
        rig.run(25.0);
        check(rig.least_wagon_cylinder() > 0.3f, "own: V then IV brakes every wagon (" + std::to_string(rig.least_wagon_cylinder()) + ")");
        rig.cab().switches[2].state = 1; // II
        rig.run(120.0);
        check(rig.most_cylinder() < 0.05f, "own: II releases");
        rig.cab().switches[2].state = 6; // VI
        rig.run(10.0);
        check(rig.train->cars().back().cylinder > 2.0f, "own: VI brakes the whole train in emergency");
        // The 367 off cuts the valve off the pipe; its УР gauge still shows
        // the valve's УР, not the one the DLL kept (testers: 0 leapt to 1.71).
        const float vented = rig.train->demands_of(0) ? rig.train->demands_of(0)->equalising_kept : -1.0f;
        rig.cab().engine.equalising = 1.71f;
        rig.cab().switches[4].state = 0;
        rig.run(1.0);
        asked = rig.train->demands_of(0);
        check(asked && asked->equalising < 0.0f, "own: the 367 off: the valve no longer works the pipe");
        check(asked && vented >= 0.0f && vented < 0.5f && std::abs(asked->equalising_kept - vented) < 0.3f,
              "own: the 367 off: the gauge keeps the valve's УР (" + std::to_string(asked ? asked->equalising_kept : -1.0f) + ")");
        rig.cab().switches[4].state = 1;
        // The separating cock (BR_RAZID1 with BR_RAZOBSHK, the ЭД9М's
        // "Кран тормозной магистрали") shut: the valve off the pipe too.
        rig.cab().switches[5].state = 0;
        rig.run(1.0);
        asked = rig.train->demands_of(0);
        check(asked && asked->equalising < 0.0f && asked->equalising_kept >= 0.0f,
              "own: the separating cock shut: the valve off the pipe, its УР still on the gauge");
        rig.cab().switches[5].state = 1;
        rig.run(1.0);
        asked = rig.train->demands_of(0);
        check(asked && asked->equalising >= 0.0f, "own: the separating cock open: the valve works the pipe");
        rig.cab().switches[2].state = 1; // II: the pipe charges again and every car releases
        rig.run(240.0);
        check(rig.train->cars().back().pipe > 4.5f, "own: after VI, II charges the pipe again (" +
                                                       std::to_string(rig.train->cars().back().pipe) + ")");
        check(rig.most_cylinder() < 0.05f, "own: and every car releases (" + std::to_string(rig.most_cylinder()) + ")");
        // Its own valve venting towards its own УР below the pipe (after an
        // overcharge by openRTS's valve) is no emergency.
        rig.cab().engine.equalising = 4.2f;
        rig.cab().engine.train_pipe_rate = -0.8f;
        rig.run(10.0);
        check(rig.most_cylinder() < 0.05f, "own: the DLL's valve venting to its own УР is not an ЭПК (" +
                                               std::to_string(rig.most_cylinder()) + ")");
        // Its ЭПК: fast, its УР standing at the pipe.
        rig.cab().engine.equalising = rig.train->cars().front().pipe;
        rig.cab().engine.train_pipe_rate = -0.9f;
        rig.run(10.0);
        check(rig.train->cars().back().cylinder > 2.0f, "own: the DLL's ЭПК still brakes in emergency");
    }

    // The cabs' 395 states by their hints: the ВЛ80С's VI..I, words.
    {
        formats::CabSwitch control;
        control.num_states = 7;
        control.state_hints = {"[VI]", "[V]", "[Vа]", "[IV]", "[III]", "[II]", "[I]"};
        const auto states = trainplugin::valve_states(control);
        check(states.size() == 7 && states[0] == 6 && states[1] == 5 && states[2] == 4 && states[5] == 1 && states[6] == 0,
              "the ВЛ80С's 395: states VI..I");
        control.state_hints = {"Отпуск и зарядка", "Поездное", "Перекрыша без питания", "Перекрыша с питанием", "VЭ", "Служебное",
                               "Экстренное"};
        const auto words = trainplugin::valve_states(control);
        std::string got;
        for (const auto w : words) got += std::to_string(w) + " ";
        check(words.size() == 7 && words[0] == 0 && words[1] == 1 && words[2] == 2 && words[3] == 3 && words[4] == 4 && words[5] == 5 &&
                  words[6] == 6,
              "states by words: " + got);
        // The ЧС2's: its VЭ "[электрическое торможение]" (was taken for V).
        control.state_hints = {"[экстренное]", "[торможение]", "[электрическое торможение]", "[перекрыша с питанием]",
                               "[перекрыша без питания]", "[поездное]", "[отпуск]"};
        const auto chs2 = trainplugin::valve_states(control);
        check(chs2.size() == 7 && chs2[0] == 6 && chs2[1] == 5 && chs2[2] == 4 && chs2[3] == 3 && chs2[4] == 2 && chs2[5] == 1 &&
                  chs2[6] == 0,
              "the ЧС2's 395: its VЭ by \"электрическое торможение\"");
        control.state_hints.clear();
        check(trainplugin::valve_states(control).size() == 7 && trainplugin::valve_states(control)[3] == 3, "no hints: I..VI");
        // MaDaDev's cabs as they name them (each list: the positions it must give).
        const struct {
            const char* cab;
            std::vector<std::string> hints;
            std::vector<int> positions;
        } cabs[] = {
            {"ЧС7", {"[экстренное]", "[торможение]", "[VЭ торможение]", "[перекрыша с питанием]", "[перекрыша без питания]", "[поездное]", "[зарядка]"},
             {6, 5, 4, 3, 2, 1, 0}},
            {"2ЭС6", {"[VI экстренное торм.]", "[V торможение]", "[Vа торможение замедленным темпом]", "[IV перекрыша с пит.]",
                      "[III перекрыша без пит.]", "[II поездное]", "[I отпуск и зарядка]"},
             {6, 5, 4, 3, 2, 1, 0}},
            {"ЭП2Д", {"[VI Положение]", "[V Положение]", "[VЭ Положение]", "[IV Положение]", "[III Положение]", "[II Положение]", "[I Положение]"},
             {6, 5, 4, 3, 2, 1, 0}},
            {"ЭД4М", {"[I Положение]", "[II Положение]", "[III Положение]", "[IV Положение]", "[VЭ Положение]", "[V Положение]", "[VI Положение]"},
             {0, 1, 2, 3, 4, 5, 6}},
            {"2ТЭ10", {"[VI Экстренное торможение]", "[V Служебное торможение]", "[Vа Торможение замедленным темпом]", "[IV Перекрыша с питанием]",
                       "[III Перекрыша без питания]", "[II Поездное]", "[I Отпуск и зарядка]"},
             {6, 5, 4, 3, 2, 1, 0}},
            {"2ЭС4К", {"[VI экстренное торм.]", "[V торможение]", "[Vэ торможение ЭПТ]", "[IV перекрыша с пит.]", "[III перекрыша без пит.]",
                       "[II поездное]", "[I отпуск и зарядка]"},
             {6, 5, 4, 3, 2, 1, 0}},
            {"ВЛ82м", {"Экстренное торможение", "Служебное торможение", "Торможение замедленным темпом/ЭПТ торможение", "Перекрыша с питанием",
                       "Перекрыша без питания", "Поездное", "Отпуск и зарядка"},
             {6, 5, 4, 3, 2, 1, 0}},
            {"ВЛ60пк", {"[Зарядка]", "[Поездное]", "[Перекрыша без питания]", "[Перекрыша с питанием]", "[Торможение ЭПТ]", "[Торможение]",
                        "[Экстренное]"},
             {0, 1, 2, 3, 4, 5, 6}},
            {"ВЛ60пк ПТ", {"[Зарядка]", "[Поездное]", "[Перекрыша без питания]", "[Перекрыша с питанием]", "[Торможение замедленным темпом]",
                           "[Торможение]", "[Экстренное]"},
             {0, 1, 2, 3, 4, 5, 6}},
            {"ЭП2К", {"[VI]", "[V]", "[Va]", "[IV]", "[III]", "[II]", "[I]"}, {6, 5, 4, 3, 2, 1, 0}},
        };
        for (const auto& cab : cabs) {
            control.state_hints = cab.hints;
            const auto read = trainplugin::valve_states(control);
            std::string listed;
            for (const auto r : read) listed += std::to_string(r) + " ";
            bool same = read.size() == cab.positions.size();
            for (std::size_t i = 0; same && i < read.size(); ++i) same = read[i] == cab.positions[i];
            check(same, std::string("the ") + cab.cab + "'s 395 by its hints: " + listed);
        }
    }

    // The blowdown buttons by their hints (testers 2026-12-07: the ВЛ82М's
    // and the ВЛ80с's «Резервуар 1/2/3» took no air): «Продувка …»,
    // «Резервуар N», «Водоотвод гл. резервуаров» held (NONFIXED); not a
    // toggle so named, not «Резервуар» without its number, not «АЗВ резерв».
    {
        formats::CabDescription cab;
        const auto button = [](const std::uint32_t id, const std::string& hint, const bool held) {
            formats::CabSwitch s;
            s.id = id;
            s.hint = hint;
            s.flags = held ? formats::cab_non_fixed : 0u;
            return s;
        };
        cab.switches = {button(1, "Продувка резервуара 1", true), button(2, "Резервуар 1 ", true), button(3, "Резервуар 3", false),
                        button(4, "Водоотвод гл. резервуаров", true), button(5, "Резервуар", true), button(6, "АЗВ резерв", true),
                        button(7, "АЗВ Продувка ГР", false)};
        const auto controls = trainplugin::brake_cab_controls({.present = true}, cab);
        check(controls.blowdowns == std::vector<std::uint32_t>{1, 2, 4},
              "blowdown buttons: «Продувка …», «Резервуар 1», «Водоотвод …» held; not a toggle, not «Резервуар» alone, not «АЗВ резерв»");
    }

    // The ВЛ80С's cab: the 395 (VI..I), the reducer (BR_REDID1 32, "[4.0]" ..
    // "[5.9]"), the combined valve (BR_KKID1 33).
    {
        formats::CabDescription cab;
        formats::CabSwitch valve;
        valve.id = 0;
        valve.num_states = 7;
        valve.state_hints = {"[VI]", "[V]", "[Vа]", "[IV]", "[III]", "[II]", "[I]"};
        formats::CabSwitch reducer;
        reducer.id = 32;
        reducer.num_states = 20;
        for (int k = 0; k < 20; ++k) reducer.state_hints.push_back("[" + std::to_string(40 + k).insert(1, ".") + "]");
        formats::CabSwitch combined;
        combined.id = 33;
        combined.num_states = 3;
        combined.state_hints = {"[Двойная тяга]", "[Нормальное]", "[Экстренное]"};
        cab.switches = {valve, reducer, combined};
        formats::EngineDefinition::BrakesLibrary ids{.present = true, .valve = 0, .reducer = 32, .combined = 33};
        const auto controls = trainplugin::brake_cab_controls(ids, cab);
        std::vector<dllhost::SwitchState> switches(34);
        switches[0].state = 5;   // II
        switches[32].state = 12; // 5.2
        switches[33].state = 1;  // normal
        auto read = controls.read(ids, switches);
        check(read.position == 1 && std::abs(read.charging - 5.2f) < 1e-4f && read.combined == 0, "the ВЛ80С: II, the reducer at 5.2, КК normal");
        switches[32].state = 8; // 4.8
        switches[33].state = 0; // double traction
        read = controls.read(ids, switches, read);
        check(std::abs(read.charging - 4.8f) < 1e-4f && read.combined == 1, "the reducer at 4.8, КК double traction");
        switches[33].state = 2;
        check(controls.read(ids, switches, read).combined == 2, "КК emergency");
        // The 367 (BR_367ID1 23, operating in state 2, BR_367OPPOL).
        ids.block = 23;
        ids.block_operating = 2;
        switches[23].state = 0;
        check(controls.read(ids, switches).blocked, "the 367 off cuts the valve off");
        switches[23].state = 2;
        check(!controls.read(ids, switches).blocked, "the 367 in its operating state");
        // The ЭП2Д's КПТ (BR_KPTID1 2) beside its 395 (3): the handle moved
        // last sets the position, the 395 at first.
        {
            formats::CabDescription ep2d;
            formats::CabSwitch kpt;
            kpt.id = 2;
            kpt.num_states = 7;
            kpt.state_hints = {"[VI Положение]", "[V Положение]", "[VЭ Положение]", "[IV Положение]",
                               "[III Положение]", "[II Положение]", "[I Положение]"};
            auto kran = kpt;
            kran.id = 3;
            ep2d.switches = {kpt, kran};
            const formats::EngineDefinition::BrakesLibrary both{.present = true, .valve = 3, .controller = 2};
            const auto handles = trainplugin::brake_cab_controls(both, ep2d);
            std::vector<dllhost::SwitchState> s(4);
            s[2].state = 3;
            s[3].state = 3;
            auto r = handles.read(both, s);
            check(r.position == 3, "the ЭП2Д: the 395's IV at first");
            s[3].state = 5;
            r = handles.read(both, s, r);
            check(r.position == 1, "the 395 to II");
            s[2].state = 1;
            r = handles.read(both, s, r);
            check(r.position == 5, "the КПТ to V sets V");
            r = handles.read(both, s, r);
            check(r.position == 5, "V held while neither moves");
            s[3].state = 0;
            r = handles.read(both, s, r);
            check(r.position == 6, "the 395 to VI after it");
            // The ЭП2Д's valve is a 394 by its hint («394 кран машиниста:»):
            // it has no controller, so its handle commands no ЭПТ (testers
            // 2026-12-13: its Va filled every cylinder by the ЭПТ).
            check(!handles.valve394 && !r.valve394, "no hint: the valve taken for a 395");
            ep2d.switches[1].hint = "394 кран машиниста:";
            const auto with394 = trainplugin::brake_cab_controls(both, ep2d);
            check(with394.valve394 && with394.read(both, s).valve394, "the ЭП2Д's «394 кран машиниста:» is a 394");
        }
        // A 394 by its hint: the number alone, not beside the 395's.
        {
            const auto is394 = [](const std::string& hint) {
                formats::CabSwitch sw;
                sw.hint = hint;
                return trainplugin::valve_is_394(sw);
            };
            check(is394("Тормоз поезда усл. 394") && is394("394 кран машиниста:") && is394("Кран 394-000-2"),
                  "a 394 by its hint: «усл. 394», «394 кран машиниста:», «394-000-2»");
            check(!is394("Тормоз поезда усл. 395") && !is394("Тормоз поезда") && !is394("Кран 3940") && !is394("Кран 394/395"),
                  "not a 394: «усл. 395», no number, «3940», both named");
        }
        // Which handle commands the ЭПТ (CabBrakeControls::valve_ep): a
        // 395's without a КПТ; not a 394's; not where the cab has a КПТ
        // (Brakes.dll gives the ЭПТ to the КПТ alone there).
        {
            trainplugin::BrakesParameters p;
            p.present = true;
            p.cabs.resize(1);
            p.cabs[0].valve = 3;
            const std::vector<dllhost::SwitchState> sw(4);
            trainplugin::CabBrakes ve;
            ve.position = 4; // VЭ / Va
            check(trainplugin::cab_brake_controls(p, 0, sw, ve, {}, 3).valve_ep, "a 395 without a КПТ: its handle commands the ЭПТ");
            auto va394 = ve;
            va394.valve394 = true;
            check(!trainplugin::cab_brake_controls(p, 0, sw, va394, {}, 3).valve_ep, "a 394: its handle commands no ЭПТ");
            p.cabs[0].controller = 2;
            check(!trainplugin::cab_brake_controls(p, 0, sw, ve, {}, 3).valve_ep, "a cab with a КПТ: its handle commands no ЭПТ");
        }
    }

    // The 367 (testers 2026-12-23, the ВЛ10 without Brakes.dll: its key
    // turned with the pipe charged, and its 254 braked with the lock off).
    {
        // The ВЛ10's: the 395 0, the 254 1, the 367 47 working at 2.
        trainplugin::BrakesParameters p;
        p.present = true;
        p.block_operating = 2;
        p.cabs.resize(1);
        p.cabs[0].valve = 0;
        p.cabs[0].independent = 1;
        p.cabs[0].block = 47;
        std::vector<dllhost::SwitchState> sw(48);
        sw[47].state = 2;
        sw[1].state = 0; // its last position (BR_FLIPCABS 0): 4 atm
        // The lock: not while the pipe holds air (the 395 in VI first).
        check(trainplugin::brake_lock_refuses(p, sw, 47, 5.0f), "the 367 does not turn with the pipe charged");
        check(trainplugin::brake_lock_refuses(p, sw, 47, 0.25f), "the 367 does not turn with 0.25 atm in the pipe");
        check(!trainplugin::brake_lock_refuses(p, sw, 47, 0.1f), "the 367 turns with the pipe vented");
        check(!trainplugin::brake_lock_refuses(p, sw, 0, 5.0f) && !trainplugin::brake_lock_refuses(p, sw, 1, 5.0f),
              "the lock holds the 367 alone, not the 395 or the 254");
        // A plain «Кран НМ» in the 367's place (BR_RAZOBSHK: the ЭД4М's, the
        // ЧС7's) turns with the pipe charged.
        auto cock = p;
        cock.separating_fitted = true;
        check(!trainplugin::brake_lock_refuses(cock, sw, 47, 5.0f), "an engine with a separating cock: its «Кран НМ» turns freely");
        // Two cabs in one car (the ЭП20's 367s at 200 and 206): not while the
        // other cab's has its key in, the pipe vented or not.
        auto two = p;
        two.cabs.resize(2);
        two.cabs[1].block = 3;
        std::vector<dllhost::SwitchState> both(48);
        both[47].state = 0;
        both[3].state = 1; // the other cab's key in, off
        check(trainplugin::brake_lock_refuses(two, both, 47, 0.0f), "the 367 does not turn while the other cab's key is in");
        both[3].state = 0;
        check(!trainplugin::brake_lock_refuses(two, both, 47, 0.0f), "the other cab's key out: the 367 turns");

        // The 367 off shuts the 254 off the cylinders: no position given,
        // the independent brake held where it was.
        trainplugin::CabBrakes on;
        const auto working = trainplugin::cab_brake_controls(p, 0, sw, on, {}, 1);
        check(working.independent == simulation::IndependentPosition::step4, "the 367 on: the 254 in its last position");
        trainplugin::CabBrakes off;
        off.blocked = true;
        const auto locked = trainplugin::cab_brake_controls(p, 0, sw, off, {}, 1);
        check(!locked.independent && !locked.independent2 && !locked.vk4 && locked.cut_off && locked.unfed,
              "the 367 off: the valve off the pipe and its feed, the 254 off the cylinders");
        // The «Кран НМ» in its place shuts the driver's valve's feed only.
        const auto nm = trainplugin::cab_brake_controls(cock, 0, sw, off, {}, 1);
        check(nm.independent == simulation::IndependentPosition::step4 && nm.cut_off && nm.unfed,
              "the «Кран НМ» shut: the 254 still works");
    }

    if (failures == 0) std::cout << "dll air: all checks passed\n";
    return failures == 0 ? 0 : 1;
}
