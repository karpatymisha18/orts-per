// The reflection and the editor's scenes (docs/scene.md, docs/editor.md 2.1,
// docs/scripting.md "The reflection"): members by type, get and set by value,
// properties, JSON5 and back, the built form; a scene's objects and their
// tree; the file saved, loaded and saved again the same; what is not known
// kept; a bad file with its line and column; the built form back to the same
// text; 10^5 objects' load time; the cars' components described; every label
// in Russian.
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <openrts/core/json5.hpp>
#include <openrts/reflect/binary.hpp>
#include <openrts/reflect/reflect.hpp>
#include <openrts/scene/components.hpp>
#include <openrts/scene/scene.hpp>
#include <openrts/scene/scene_file.hpp>
#include <openrts/simulation/car_components.hpp>
#include <openrts/simulation/cargo.hpp>
#include <openrts/ui/text.hpp>

namespace sample {

enum class Mode : std::int8_t { off = 0, slow = 1, fast = 2 };

struct Nested {
    std::string tag = "a";
    float weight = 1.5f;
};
void describe(openrts::reflect::Type<Nested>& type);

struct Sample {
    bool flag = false;
    std::int8_t small = 0;
    std::uint16_t word = 0;
    std::int32_t whole = 0;
    std::uint64_t big = 0;
    float single = 0.1f;
    double real = 0.1;
    std::string text = "текст";
    openrts::reflect::AssetPath asset{"GLOBAL/SHAPES/a.s"};
    openrts::reflect::ObjectRef target;
    glm::vec2 flat{1.0f, 2.0f};
    glm::dvec3 place{0.0};
    glm::quat turn = glm::identity<glm::quat>();
    Mode mode = Mode::slow;
    std::optional<int> maybe;
    std::vector<int> numbers;
    std::array<float, 3> three{};
    std::vector<Nested> nested_list;
    Nested nested;
    int hidden = 7;

    [[nodiscard]] int twice() const noexcept { return whole * 2; }
    [[nodiscard]] int secret() const { return hidden; }
    void set_secret(const int value) { hidden = value; }
};

void describe(openrts::reflect::Type<Nested>& type) {
    type.name("Nested");
    type.field("tag", &Nested::tag);
    type.field("weight", &Nested::weight);
}

void describe(openrts::reflect::Type<Sample>& type) {
    type.name("Sample");
    type.field("flag", &Sample::flag);
    type.field("small", &Sample::small);
    type.field("word", &Sample::word);
    type.field("whole", &Sample::whole);
    type.field("big", &Sample::big);
    type.field("single", &Sample::single);
    type.field("real", &Sample::real);
    type.field("text", &Sample::text);
    type.field("asset", &Sample::asset);
    type.field("target", &Sample::target);
    type.field("flat", &Sample::flat);
    type.field("place", &Sample::place);
    type.field("turn", &Sample::turn);
    type.choice("mode", &Sample::mode, {{Mode::off, "off"}, {Mode::slow, "slow"}, {Mode::fast, "fast"}});
    type.field("maybe", &Sample::maybe);
    type.field("numbers", &Sample::numbers);
    type.field("three", &Sample::three);
    type.field("nested_list", &Sample::nested_list);
    type.field("nested", &Sample::nested);
    type.property("twice", &Sample::twice);
    type.property("secret", &Sample::secret, &Sample::set_secret);
    type.renamed("count", "whole");
}

} // namespace sample

namespace {

using namespace openrts;
namespace json5 = core::json5;
using reflect::Value;

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

bool contains(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

bool any_contains(const std::vector<std::string>& lines, const std::string& part) {
    for (const auto& line : lines) {
        if (contains(line, part)) return true;
    }
    return false;
}

const reflect::Member& member(const std::string& name) {
    return *reflect::type_of<sample::Sample>().find(name);
}

void members_by_value() {
    sample::Sample s;
    const auto& type = reflect::type_of<sample::Sample>();
    check(type.name == "Sample" && type.members.size() == 21, "Sample: its 21 members");
    check(member("small").type.scalar == reflect::Scalar::i8 && member("word").type.scalar == reflect::Scalar::u16,
          "whole numbers keep their widths");
    check(member("single").type.scalar == reflect::Scalar::f32 && member("real").type.scalar == reflect::Scalar::f64,
          "reals keep theirs");

    check(member("small").set(&s, Value(std::int64_t{-100})) && s.small == -100, "an int8 takes -100");
    check(!member("small").set(&s, Value(std::int64_t{300})) && s.small == -100, "an int8 refuses 300, keeps -100");
    check(!member("word").set(&s, Value(std::int64_t{-1})), "a uint16 refuses -1");
    check(member("word").set(&s, Value(65535.0)) && s.word == 65535, "a uint16 takes a whole real 65535");
    check(!member("whole").set(&s, Value(2.5)), "a whole number refuses 2.5");
    check(member("single").set(&s, Value(std::int64_t{3})) && s.single == 3.0f, "a float takes a whole number");
    check(!member("flag").set(&s, Value(std::int64_t{1})), "a bool refuses a number");
    check(member("text").set(&s, Value(std::string("новый"))) && s.text == "новый", "a string");
    check(std::get<std::string>(member("asset").get(&s)) == "GLOBAL/SHAPES/a.s", "an asset's path");
    check(member("target").set(&s, Value(std::int64_t{42})) && s.target.id == 42, "an object by id");
    check(member("target").set(&s, Value{}) && s.target.id == 0, "an object: none is 0");

    check(member("turn").set(&s, Value(reflect::Vector{0.0, 0.0, 0.70710678, 0.70710678})) &&
              std::abs(s.turn.z - 0.70710678f) < 1e-6f && std::abs(s.turn.w - 0.70710678f) < 1e-6f,
          "a quaternion as x, y, z, w");
    const auto turn = std::get<reflect::Vector>(member("turn").get(&s));
    check(std::abs(turn[2] - 0.70710678) < 1e-6 && std::abs(turn[3] - 0.70710678) < 1e-6, "and back as x, y, z, w");

    check(std::get<std::string>(member("mode").get(&s)) == "slow", "a choice by its name");
    check(member("mode").set(&s, Value(std::string("fast"))) && s.mode == sample::Mode::fast, "set by name");
    check(!member("mode").set(&s, Value(std::string("warp"))) && s.mode == sample::Mode::fast, "an unknown name refused");
    check(member("mode").set(&s, Value(std::int64_t{0})) && s.mode == sample::Mode::off, "set by number");
    s.mode = static_cast<sample::Mode>(9);
    check(std::get<std::int64_t>(member("mode").get(&s)) == 9, "a value with no name: its number");
    s.mode = sample::Mode::slow;

    check(std::holds_alternative<std::monostate>(member("maybe").get(&s)), "an optional left empty is none");
    check(member("maybe").set(&s, Value(std::int64_t{5})) && s.maybe == 5, "an optional set");
    check(member("maybe").set(&s, Value{}) && !s.maybe, "and emptied");

    s.whole = 21;
    check(std::get<std::int64_t>(member("twice").get(&s)) == 42, "a read-only property by its getter");
    check(!member("twice").set(&s, Value(std::int64_t{1})) && !member("twice").saved(), "is not set, not saved");
    check(member("secret").set(&s, Value(std::int64_t{99})) && s.hidden == 99 && member("secret").saved(),
          "a property with a setter");
    check(type.find("count") == &member("whole"), "an old name finds the field");
}

void json5_and_back() {
    sample::Sample s;
    s.flag = true;
    s.small = -5;
    s.big = 9007199254740991ull;
    s.place = {1024.125, -0.5, 1e-9};
    s.maybe = 3;
    s.numbers = {1, -2, 3};
    s.three = {0.25f, 0.5f, 0.75f};
    s.nested_list = {{"x", 0.1f}, {"y", 2.0f}};
    s.nested.tag = "вложенный";
    s.hidden = 12;
    const auto tree = reflect::to_json5(s);
    const auto text = json5::write(tree);
    check(contains(text, "single: 0.1,") && contains(text, "real: 0.1,"), "a float written with as few digits: " + text);
    check(contains(text, "big: 9007199254740991"), "a 53-bit whole number exactly");
    check(contains(text, "mode: \"slow\"") && contains(text, "maybe: 3") && contains(text, "secret: 12"),
          "a choice by name, an optional, a property with a setter");
    check(!contains(text, "twice"), "a read-only property is not written");
    check(contains(text, "nested_list: [{ tag: \"x\", weight: 0.1 }, { tag: \"y\", weight: 2 }]"), "a list of structures");

    const auto parsed = json5::parse(text);
    check(parsed.ok(), "it parses back: " + parsed.error);
    sample::Sample back;
    reflect::Reading reading;
    reflect::from_json5(back, *parsed.value, reading);
    check(reading.issues.empty(), "read back with no issues");
    check(json5::write(reflect::to_json5(back)) == text, "and written the same");
    check(back.place == s.place && back.big == s.big && back.hidden == 12 && back.nested.tag == "вложенный",
          "the values themselves");

    // Old names, wrong types, too many items, unknown members.
    const auto other = json5::parse(R"({
        count: 7,
        single: "much",
        three: [1, 2, 3, 4],
        mode: "warp",
        nested: { tag: 5, colour: 1 },
        later: [1, 2],
    })");
    sample::Sample read;
    std::vector<std::pair<std::string, json5::Value>> unknown;
    reflect::Reading with{.issues = {}, .unknown = &unknown, .skip = {}};
    reflect::from_json5(read, *other.value, with);
    check(read.whole == 7, "an old name read into the field now");
    check(read.single == 0.1f && any_contains(with.issues, "line 3, column 17: Sample.single: a number expected"),
          "a wrong type: its place, the default kept");
    check(read.three[2] == 3.0f && any_contains(with.issues, "Sample.three: at most 3 items"), "a std::array's extra items left out");
    check(read.mode == sample::Mode::slow && any_contains(with.issues, "Sample.mode: one of off, slow, fast expected"),
          "an unknown name: the choices listed");
    check(any_contains(with.issues, "Sample.nested.tag: a string expected") &&
              any_contains(with.issues, "Sample.nested.colour: not a field of Nested"),
          "inside a structure: told, not kept");
    check(unknown.size() == 1 && unknown[0].first == "later", "an unknown member at the top kept");
}

void binary_trees() {
    const auto parsed = json5::parse(R"({ a: [0, -0, 1.5, -7, 9007199254740993, 1e300, NaN, -Infinity],
        s: "строка", s2: "строка", t: true, f: false, n: null, o: { inner: [] }, e: {} })");
    auto tree = *parsed.value;
    json5::Value single;
    single.kind = json5::Kind::number;
    single.number = static_cast<double>(0.1f);
    single.single = true;
    tree.members.emplace_back("single", single);
    const auto bytes = reflect::binary::encode(tree);
    const auto back = reflect::binary::decode(bytes);
    check(back.ok(), "a tree decodes: " + back.error);
    check(json5::write(*back.value) == json5::write(tree), "and is the same tree: " + json5::write(*back.value));
    check(std::signbit(back.value->find("a")->items[1].number), "-0 kept");
    check(back.value->find("single")->single, "a float's mark kept");
    check(reflect::binary::encode(*back.value) == bytes, "encoded again the same bytes");

    std::size_t clean = 0;
    for (std::size_t cut = 0; cut < bytes.size(); ++cut) {
        if (!reflect::binary::decode(std::span(bytes.data(), cut)).ok()) ++clean;
    }
    check(clean == bytes.size(), "every shortened copy refused");
    auto newer = bytes;
    newer[4] = reflect::binary::version + 1;
    check(contains(reflect::binary::decode(newer).error, "newer openRTS"), "a newer version refused");
    auto junk = bytes;
    junk[0] = 'X';
    check(contains(reflect::binary::decode(junk).error, "not an openRTS built file"), "not one of ours");
}

void scene_objects() {
    scene::Scene scene;
    auto& a = scene.create("A");
    auto& b = scene.create("B", &a);
    auto& c = scene.create("C", &a);
    auto& d = scene.create("D", &c);
    std::set<scene::ObjectId> ids{a.id(), b.id(), c.id(), d.id()};
    check(ids.size() == 4 && !ids.contains(0) && *ids.rbegin() <= scene::max_object_id, "random ids, below 2^53");
    check(scene.roots().size() == 1 && a.children().size() == 2 && d.parent() == &c, "the tree");
    const auto ordered = scene.ordered();
    check(ordered.size() == 4 && ordered[0] == &a && ordered[1] == &b && ordered[2] == &c && ordered[3] == &d,
          "each before its children, in order");
    check(!scene.set_parent(a, &d), "under its own child: refused");
    check(scene.set_parent(d, nullptr) && scene.roots().size() == 2 && c.children().empty(), "made a root");
    auto& light = a.add<scene::Light>();
    check(&a.add<scene::Light>() == &light && a.components().size() == 2, "one of each type");
    check(a.get<scene::Light>() == &light && !a.get<scene::Model>(), "found by type");
    check(a.find("Light") == &light && a.find("Transform") == &a.transform(), "found by name");
    check(!a.remove(a.transform()) && a.remove(light) && a.components().size() == 1, "the Transform stays");
    bool threw = false;
    try {
        scene.create("again", nullptr, b.id());
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    check(threw, "an id taken throws");
    scene.destroy(a);
    check(scene.size() == 1 && scene.find(b.id()) == nullptr && scene.roots().size() == 1, "destroyed with its children");
}

scene::Registry registry() {
    scene::Registry out;
    scene::register_scene_components(out);
    return out;
}

const std::string station_text = R"(// openRTS scene
{
  format: "openrts.scene",
  version: 1,
  objects: [
    { id: 4503599627370517, name: "Станция", components: [
        { type: "Transform", position: [1024.5, 12, -340.25], rotation: [0, 0, 0, 1], scale: [1, 1, 1] },
    ]},
    { id: 1125899906842701, name: "Фонарь", parent: 4503599627370517, components: [
        { type: "Transform", position: [3, 0, 5], rotation: [0, 0, 0, 1], scale: [1, 1, 1] },
        { type: "Model", file: "ROUTES/Kuban_openrts/SHAPES/lamp.s" },
        { type: "Light", colour: [1, 0.9, 0.7], intensity: 1, range: 25, half_angle: 30, kind: "cone" },
    ]},
  ],
}
)";

void scene_files() {
    const auto types = registry();
    {
        scene::Scene scene;
        auto& station = scene.create("Станция", nullptr, 4503599627370517);
        station.transform().position = {1024.5, 12.0, -340.25};
        auto& lamp = scene.create("Фонарь", &station, 1125899906842701);
        lamp.transform().position = {3.0, 0.0, 5.0};
        lamp.add<scene::Model>().file.path = "ROUTES/Kuban_openrts/SHAPES/lamp.s";
        lamp.add<scene::Light>().colour = {1.0f, 0.9f, 0.7f};
        const auto text = scene::save_scene(scene);
        check(text == station_text, "the file as docs/scene.md shows it:\n" + text);
    }
    const auto loaded = scene::load_scene(station_text, types);
    check(loaded.ok() && loaded.warnings.empty(), "it loads: " + loaded.error);
    check(scene::save_scene(*loaded.scene) == station_text, "saved again the same");
    const auto* lamp = loaded.scene->find(1125899906842701);
    check(lamp && lamp->parent() && lamp->parent()->id() == 4503599627370517 && lamp->get<scene::Light>() &&
              lamp->get<scene::Light>()->colour.y == 0.9f,
          "its objects and values");

    // What is not known, kept as it was read; a child before its parent;
    // an object off; a long component a member per line.
    const std::string other = R"(// openRTS scene
{
  format: "openrts.scene",
  version: 1,
  objects: [
    { id: 7, name: "Child", parent: 5, active: false, components: [
        { type: "Transform", position: [0, 0, 0], rotation: [0, 0, 0, 1], scale: [2, 2, 2] },
        { type: "Signal", head: "Р1", aspects: [1, 2, { lens: "green" }] },
        { type: "Light", colour: [1, 1, 1], intensity: 2, range: 25, half_angle: 30, kind: "sphere", glow: 0.5 },
    ]},
    { id: 5, name: "Parent", components: [
        { type: "Transform", position: [0, 0, 0], rotation: [0, 0, 0, 1], scale: [1, 1, 1] },
        { type: "Model", file: "ROUTES/Some_route_with_a_rather_long_name/SHAPES/Station_buildings/a_model_with_a_long_name_as_well_for_the_line_limit_of_one_hundred_and_sixty.s" },
        { type: "MstsLink", tile_x: -5000, tile_z: 14999, uid: 4294967295 },
    ]},
  ],
}
)";
    const auto read = scene::load_scene(other, types);
    check(read.ok() && read.warnings.empty(), "a scene with unknown parts loads: " + read.error);
    const auto again = scene::save_scene(*read.scene);
    check(contains(again, R"({ type: "Signal", head: "Р1", aspects: [1, 2, { lens: "green" }] },)"),
          "an unknown component written back as it was");
    check(contains(again, R"(kind: "sphere", glow: 0.5 },)"), "an unknown field written back after the known ones");
    check(contains(again, "    { id: 7, name: \"Child\", parent: 5, active: false, components: ["), "an object off");
    check(again.find("id: 5,") < again.find("id: 7,"), "the parent written first");
    check(contains(again, "        {\n          type: \"Model\",\n          file: \"ROUTES/"), "a long component a member per line");
    check(contains(again, "uid: 4294967295"), "a uint32's top value");
    const auto third = scene::load_scene(again, types);
    check(third.ok() && scene::save_scene(*third.scene) == again, "and that saved again the same");

    // Built: JSON5 → built → JSON5 the same.
    const auto built = scene::build_scene(*read.scene);
    const auto from_built = scene::load_built_scene(built, types);
    check(from_built.ok() && scene::save_scene(*from_built.scene) == again, "the built form gives the same text");
    check(built.size() < again.size(), "and is smaller: " + std::to_string(built.size()) + " < " + std::to_string(again.size()));

    // Plain JSON for MCP.
    const auto strict = scene::save_scene(*read.scene, {.strict = true});
    check(strict.front() == '{' && contains(strict, "\"format\": \"openrts.scene\"") && contains(strict, ",\n") &&
              !contains(strict, ",\n    ]") && !contains(strict, ",\n  ]") && !contains(strict, "},\n    ]"),
          "strict JSON: keys quoted, no comma after the last item");
    const auto strict_read = scene::load_scene(strict, types);
    check(strict_read.ok() && scene::save_scene(*strict_read.scene) == again, "and reads back the same");
}

void bad_files() {
    const auto types = registry();
    const auto syntax = scene::load_scene("{\n  format: \"openrts.scene\",\n  version: 1\n  objects: [],\n}", types);
    check(!syntax.ok() && contains(syntax.error, "line 4"), "a syntax error with its line: " + syntax.error);
    check(contains(scene::load_scene("{ format: \"x\", version: 1, objects: [] }", types).error, "not an openRTS scene"),
          "another format");
    check(contains(scene::load_scene("{ format: \"openrts.scene\", version: 2, objects: [] }", types).error, "newer openRTS"),
          "a newer version");
    const auto twice = scene::load_scene("{ format: \"openrts.scene\", version: 1, objects: [\n { id: 3 },\n { id: 3 } ] }", types);
    check(!twice.ok() && contains(twice.error, "line 3") && contains(twice.error, "id 3 twice"), "an id twice: " + twice.error);
    check(!scene::load_scene("{ format: \"openrts.scene\", version: 1, objects: [ { id: 9007199254740992 } ] }", types).ok(),
          "an id of 2^53 refused");

    const auto warned = scene::load_scene(R"({ format: "openrts.scene", version: 1, objects: [
    { id: 1, name: "A", parent: 99, components: [
        { type: "Light", range: "far", kind: "laser" },
        { type: "Light" },
        { no_type: 1 },
    ]},
] })",
                                          types);
    check(warned.ok(), "values wrong: it still loads");
    const auto* object = warned.scene ? warned.scene->find(1) : nullptr;
    check(object && !object->parent() && object->get<scene::Light>() && object->get<scene::Light>()->range == 25.0f,
          "a parent not found: a root; a wrong value: the default");
    check(any_contains(warned.warnings, "object 1: line 2, column 33: parent 99 not found"), "the parent's warning");
    check(any_contains(warned.warnings, "object 1: line 3, column 33: Light.range: a number expected"), "the value's place");
    check(any_contains(warned.warnings, "Light.kind: one of cone, sphere expected"), "the choice's names");
    check(any_contains(warned.warnings, "line 4, column 9: Light twice"), "a component twice");
    check(any_contains(warned.warnings, "line 5, column 9: a component { type:"), "a component with no type");
}

void many_objects() {
    const auto types = registry();
    constexpr std::size_t count = 100000;
    scene::Scene scene;
    scene::Object* group = nullptr;
    for (std::size_t i = 0; i < count; ++i) {
        if (i % 100 == 0) group = nullptr;
        auto& object = scene.create("Объект " + std::to_string(i), group);
        if (!group) group = &object;
        object.transform().position = {static_cast<double>(i) * 0.37, 1.25, -static_cast<double>(i) * 1.5};
        object.add<scene::Model>().file.path = "ROUTES/Kuban_openrts/SHAPES/house" + std::to_string(i % 50) + ".s";
        if (i % 10 == 0) object.add<scene::Light>().range = 10.0f + static_cast<float>(i % 7);
    }
    const auto text = scene::save_scene(scene);
    const auto built = scene::build_scene(scene);

    const auto t0 = std::chrono::steady_clock::now();
    const auto loaded = scene::load_scene(text, types);
    const auto t1 = std::chrono::steady_clock::now();
    const auto from_built = scene::load_built_scene(built, types);
    const auto t2 = std::chrono::steady_clock::now();
    const auto ms = [](const auto a, const auto b) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
    };
    // Where the time goes: the tree (parsed, decoded), the scene from it.
    const auto p0 = std::chrono::steady_clock::now();
    const auto tree = json5::parse(text);
    const auto p1 = std::chrono::steady_clock::now();
    const auto decoded = reflect::binary::decode(built);
    const auto p2 = std::chrono::steady_clock::now();
    const auto from_tree = scene::scene_from_json5(*decoded.value, types);
    const auto p3 = std::chrono::steady_clock::now();
    std::cout << "10^5 objects: JSON5 " << text.size() / 1024 << " KiB loaded in " << ms(t0, t1) << " ms, built "
              << built.size() / 1024 << " KiB in " << ms(t1, t2) << " ms (parsed " << ms(p0, p1) << " ms, decoded "
              << ms(p1, p2) << " ms, the scene from the tree " << ms(p2, p3) << " ms)\n";
    check(tree.ok() && from_tree.ok(), "the parts timed");
    check(loaded.ok() && loaded.scene->size() == count && loaded.warnings.empty(), "10^5 objects from JSON5");
    check(from_built.ok() && from_built.scene->size() == count, "and from the built form");
    check(ms(t0, t1) < 30000 && ms(t1, t2) < 30000, "in a sane time");
}

void car_components() {
    simulation::CarComponents car;
    car.doors.doors = {{"Left1", 0, 2, 2.5f, 0.75f, true}, {"Right1", 1, 1, 2.5f, 0.0f, std::nullopt}};
    car.doors.groups = {2, 1, 0};
    car.doors.groups_open = 0b10;
    car.lights.runners.resize(2);
    car.lights.runners[1] = {0.5f, 1.25f, 3};
    car.lights.lit = {0, 1};
    car.pantographs.wanted = 0b01;
    car.pantographs.rise[0] = 0.4f;
    const auto text = json5::write(reflect::to_json5(car));
    check(contains(text, R"(doors: { doors: [{ name: "Left1", index: 0, group: 2, time: 2.5, open: 0.75, wanted: true }, )"
                         R"({ name: "Right1", index: 1, group: 1, time: 2.5, open: 0, wanted: null }])"),
          "the doors: " + text);
    check(contains(text, "rise: [0.4, 0, 0, 0, 0, 0, 0, 0]"), "the pantographs' rise");
    simulation::CarComponents back;
    reflect::Reading reading;
    reflect::from_json5(back, *json5::parse(text).value, reading);
    check(reading.issues.empty() && json5::write(reflect::to_json5(back)) == text, "read back the same");
    check(back.doors.doors[0].wanted == true && !back.doors.doors[1].wanted && back.lights.runners[1].state == 3,
          "an optional and a light's state");
    const auto decoded = reflect::binary::decode(reflect::binary::encode(reflect::to_json5(car)));
    check(decoded.ok() && json5::write(*decoded.value) == text, "through the built form");

    simulation::CarCargo cargo;
    simulation::CarLoad load;
    load.cargo = 3;
    load.area = 1;
    load.volume = 12.5f;
    load.mass = 20000.0f;
    load.arriving = 2;
    cargo.restore({load});
    const auto cargo_text = json5::write(reflect::to_json5(cargo));
    check(cargo_text == R"({ loads: [{ cargo: 3, object: "", area: 1, volume: 12.5, mass: 20000, count: 1, )"
                        R"(position: [0, 0, 0], extent: [0, 0, 0] }] })",
          "cargo: its loads, not how they are seen: " + cargo_text);
    simulation::CarCargo cargo_back;
    reflect::Reading cargo_reading;
    reflect::from_json5(cargo_back, *json5::parse(cargo_text).value, cargo_reading);
    check(cargo_reading.issues.empty() && cargo_back.loads().size() == 1 && cargo_back.loads()[0].mass == 20000.0f,
          "given back by restore()");
    const auto* mass = reflect::type_of<simulation::CarCargo>().find("load_mass");
    check(mass && mass->read_only && std::get<double>(mass->get(&cargo)) == 20000.0, "a read-only property: the load's mass");
}

// Every label and unit the inspector would show has its Russian.
void labels_in_russian() {
    std::set<std::string_view> known;
    for (const auto& [english, russian] : ui::russian_texts()) known.insert(english);
    const auto has_letters = [](const std::string_view text) {
        for (const char c : text) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) return true;
        }
        return false;
    };
    std::set<const reflect::TypeInfo*> seen;
    std::size_t labels = 0;
    const auto walk = [&](const auto& self, const reflect::TypeInfo& type) -> void {
        if (!seen.insert(&type).second) return;
        for (const auto& m : type.members) {
            for (const auto text : {m.meta.label, m.meta.unit}) {
                if (text.empty() || !has_letters(text)) continue;
                ++labels;
                check(known.contains(text), "no Russian for \"" + std::string(text) + "\" (" + type.name + "." + m.name + ")");
            }
            const auto* item = &m.type;
            while (item->kind == reflect::Kind::list) item = item->element.get();
            if (item->kind == reflect::Kind::structure) self(self, *item->structure);
        }
    };
    for (const auto* type : registry().types()) walk(walk, *type);
    walk(walk, reflect::type_of<simulation::CarComponents>());
    walk(walk, reflect::type_of<simulation::CarCargo>());
    check(labels > 40, "the labels walked: " + std::to_string(labels));
}

} // namespace

int main() {
    members_by_value();
    json5_and_back();
    binary_trees();
    scene_objects();
    scene_files();
    bad_files();
    many_objects();
    car_components();
    labels_in_russian();
    if (failures == 0) std::cout << "scene: all checks passed\n";
    return failures == 0 ? 0 : 1;
}
