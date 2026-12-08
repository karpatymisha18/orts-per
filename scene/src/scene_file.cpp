#include <openrts/scene/scene_file.hpp>

#include <cmath>
#include <string>

#include <openrts/reflect/binary.hpp>

namespace openrts::scene {

namespace json5 = core::json5;

namespace {

constexpr std::string_view format_name = "openrts.scene";
// A component longer than this on one line is written a member per line.
constexpr std::size_t line_limit = 160;

json5::Value number(const double value) {
    json5::Value out;
    out.kind = json5::Kind::number;
    out.number = value;
    return out;
}

json5::Value string(const std::string_view text) {
    json5::Value out;
    out.kind = json5::Kind::string;
    out.string = text;
    return out;
}

json5::Value component_to_json5(const Component& component) {
    json5::Value out = reflect::to_json5(component.type(), component.data());
    out.members.insert(out.members.begin(), {"type", string(component.type_name())});
    for (const auto& kept : component.unknown) out.members.push_back(kept);
    return out;
}

// A whole id in 1 .. 2^53 - 1.
bool object_id(const json5::Value& value, ObjectId& out) {
    if (!value.is_number() || !(value.number >= 1.0 && value.number <= static_cast<double>(max_object_id)) ||
        value.number != std::floor(value.number))
        return false;
    out = static_cast<ObjectId>(value.number);
    return true;
}

std::string place(const json5::Value& value) {
    return value.line > 0 ? value.where() + ": " : std::string();
}

} // namespace

json5::Value scene_to_json5(const Scene& scene) {
    json5::Value objects;
    objects.kind = json5::Kind::array;
    const auto ordered = scene.ordered();
    objects.items.reserve(ordered.size());
    for (const Object* object : ordered) {
        json5::Value item;
        item.kind = json5::Kind::object;
        item.members.emplace_back("id", number(static_cast<double>(object->id())));
        item.members.emplace_back("name", string(object->name));
        if (object->parent()) item.members.emplace_back("parent", number(static_cast<double>(object->parent()->id())));
        if (!object->active) {
            json5::Value off;
            off.kind = json5::Kind::boolean;
            item.members.emplace_back("active", off);
        }
        json5::Value components;
        components.kind = json5::Kind::array;
        for (const auto& component : object->components()) components.items.push_back(component_to_json5(*component));
        item.members.emplace_back("components", std::move(components));
        objects.items.push_back(std::move(item));
    }
    json5::Value root;
    root.kind = json5::Kind::object;
    root.members.emplace_back("format", string(format_name));
    root.members.emplace_back("version", number(scene_format_version));
    root.members.emplace_back("objects", std::move(objects));
    return root;
}

std::string save_scene(const Scene& scene, const SaveOptions& options) {
    const bool strict = options.strict;
    const json5::WriteOptions write{.strict = strict};
    const auto key = [&](const std::string_view name) { return json5::key(name, strict) + ": "; };
    // JSON5: a comma after every item (diffs that read); JSON: between them.
    const auto comma = [&](const std::size_t i, const std::size_t count) {
        return !strict || i + 1 < count ? "," : "";
    };
    const auto tree = scene_to_json5(scene);
    const auto& objects = tree.find("objects")->items;

    std::string out;
    if (!strict) out += "// openRTS scene\n";
    out += "{\n";
    out += "  " + key("format") + json5::quote(format_name) + ",\n";
    out += "  " + key("version") + std::to_string(scene_format_version) + ",\n";
    out += "  " + key("objects") + "[\n";
    for (std::size_t i = 0; i < objects.size(); ++i) {
        const auto& object = objects[i];
        out += "    { ";
        const json5::Value* components = nullptr;
        for (const auto& [name, value] : object.members) {
            if (name == "components") {
                components = &value;
                continue;
            }
            out += key(name) + json5::write(value, write) + ", ";
        }
        out += key("components") + "[\n";
        for (std::size_t c = 0; c < components->items.size(); ++c) {
            const auto& component = components->items[c];
            const auto line = json5::write(component, write);
            if (line.size() + 8 <= line_limit || component.members.size() < 2) {
                out += "        " + line + comma(c, components->items.size()) + "\n";
                continue;
            }
            out += "        {\n";
            for (std::size_t m = 0; m < component.members.size(); ++m) {
                const auto& [name, value] = component.members[m];
                out += "          " + key(name) + json5::write(value, write) + comma(m, component.members.size()) + "\n";
            }
            out += std::string("        }") + comma(c, components->items.size()) + "\n";
        }
        out += std::string("    ]}") + comma(i, objects.size()) + "\n";
    }
    out += std::string("  ]") + (strict ? "" : ",") + "\n";
    out += "}\n";
    return out;
}

LoadResult scene_from_json5(const json5::Value& tree, const Registry& registry) {
    LoadResult result;
    const auto fail = [&](const json5::Value& at, const std::string& what) {
        result.scene.reset();
        result.error = place(at) + what;
        return std::move(result);
    };
    if (!tree.is_object()) return fail(tree, "an object { } expected");
    const auto* format = tree.find("format");
    if (!format || !format->is_string() || format->string != format_name)
        return fail(format ? *format : tree, "not an openRTS scene (format: \"openrts.scene\" expected)");
    const auto* version = tree.find("version");
    if (!version || !version->is_number() || version->number < 1.0 || version->number != std::floor(version->number))
        return fail(version ? *version : tree, "version: a whole number from 1 expected");
    if (version->number > scene_format_version)
        return fail(*version, "made by a newer openRTS (scene version " + json5::number(version->number) +
                                  ", this one reads up to " + std::to_string(scene_format_version) + ")");
    const auto* objects = tree.find("objects");
    if (!objects || !objects->is_array()) return fail(objects ? *objects : tree, "objects: an array [ ] expected");

    result.scene = std::make_unique<Scene>();
    Scene& scene = *result.scene;
    scene.reserve(objects->items.size());
    auto& warnings = result.warnings;

    // The objects first; a parent after its child is found once all are made.
    struct Read {
        Object* object;
        const json5::Value* source;
        const json5::Value* parent;
    };
    std::vector<Read> read;
    read.reserve(objects->items.size());
    for (const auto& item : objects->items) {
        if (!item.is_object()) return fail(item, "an object { } expected");
        const auto* id_value = item.find("id");
        ObjectId id = 0;
        if (!id_value || !object_id(*id_value, id))
            return fail(id_value ? *id_value : item, "id: a whole number from 1 to 2^53 - 1 expected");
        if (scene.find(id)) return fail(*id_value, "id " + std::to_string(id) + " twice");
        std::string name;
        if (const auto* value = item.find("name")) {
            if (value->is_string()) name = value->string;
            else warnings.push_back("object " + std::to_string(id) + ": " + place(*value) + "name: a string expected");
        }
        // Under its parent at once when it came before (as saved files have
        // it); else a root till all are made.
        const auto* parent = item.find("parent");
        if (parent && parent->is_null()) parent = nullptr;
        ObjectId parent_id = 0;
        Object* up = parent && object_id(*parent, parent_id) ? scene.find(parent_id) : nullptr;
        Object& object = scene.create(std::move(name), up, id);
        if (const auto* value = item.find("active")) {
            if (value->is_boolean()) object.active = value->boolean;
            else warnings.push_back("object " + std::to_string(id) + ": " + place(*value) + "active: true or false expected");
        }
        read.push_back({&object, &item, up ? nullptr : parent});
    }

    for (const auto& [object, source, parent] : read) {
        if (!parent) continue;
        const auto who = [object] { return "object " + std::to_string(object->id()) + ": "; };
        ObjectId id = 0;
        Object* found = object_id(*parent, id) ? scene.find(id) : nullptr;
        if (!found) warnings.push_back(who() + place(*parent) + "parent " + json5::write(*parent) + " not found: made a root");
        else if (!scene.set_parent(*object, found))
            warnings.push_back(who() + place(*parent) + "parent " + std::to_string(id) + " is under it: made a root");
    }

    for (const auto& [object, source, parent] : read) {
        const auto who = [object] { return "object " + std::to_string(object->id()) + ": "; };
        const auto* components = source->find("components");
        if (!components) continue;
        if (!components->is_array()) {
            warnings.push_back(who() + place(*components) + "components: an array [ ] expected");
            continue;
        }
        bool transform_read = false;
        for (const auto& item : components->items) {
            const auto* type = item.is_object() ? item.find("type") : nullptr;
            if (!type || !type->is_string()) {
                warnings.push_back(who() + place(item) + "a component { type: \"…\", … } expected: left out");
                continue;
            }
            Component* component = nullptr;
            const auto* known = registry.find(type->string);
            // The Transform is every object's own, the registry's or not.
            if (known ? known == &object->transform().type() : type->string == "Transform") {
                if (transform_read) {
                    warnings.push_back(who() + place(item) + "Transform twice: the later left out");
                    continue;
                }
                transform_read = true;
                component = &object->transform();
            } else if (auto made = known ? registry.make(type->string) : nullptr) {
                const auto* kept = made.get();
                component = &object->add(std::move(made));
                if (component != kept) {
                    warnings.push_back(who() + place(item) + known->name + " twice: the later left out");
                    continue;
                }
            } else {
                // Not known: kept as it was read.
                component = &object->add(std::make_unique<Unknown>(type->string));
            }
            reflect::Reading reading{.issues = {}, .unknown = &component->unknown, .skip = "type"};
            reflect::from_json5(component->type(), component->data(), item, reading);
            for (auto& issue : reading.issues) warnings.push_back(who() + issue);
        }
    }
    return result;
}

LoadResult load_scene(const std::string_view text, const Registry& registry) {
    const auto parsed = json5::parse(text);
    if (!parsed.ok()) {
        LoadResult result;
        result.error = parsed.error;
        return result;
    }
    return scene_from_json5(*parsed.value, registry);
}

std::vector<std::uint8_t> build_scene(const Scene& scene) {
    return reflect::binary::encode(scene_to_json5(scene));
}

LoadResult load_built_scene(const std::span<const std::uint8_t> bytes, const Registry& registry) {
    auto decoded = reflect::binary::decode(bytes);
    if (!decoded.ok()) {
        LoadResult result;
        result.error = decoded.error;
        return result;
    }
    return scene_from_json5(*decoded.value, registry);
}

} // namespace openrts::scene
