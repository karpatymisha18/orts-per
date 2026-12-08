#include <openrts/reflect/reflect.hpp>

#include <cmath>
#include <string>

namespace openrts::reflect {

namespace json5 = core::json5;

bool detail::to_real(const Value& value, double& out) {
    if (const auto* real = std::get_if<double>(&value)) {
        out = *real;
        return true;
    }
    if (const auto* whole = std::get_if<std::int64_t>(&value)) {
        out = static_cast<double>(*whole);
        return true;
    }
    return false;
}

Value Member::get(const void* object) const {
    if (!type.get) return {};
    if (!property) return type.get(address(object));
    const auto value = load(object);
    return type.get(value.get());
}

bool Member::set(void* object, const Value& value) const {
    if (!type.set || read_only) return false;
    if (!property) return type.set(address(object), value);
    const auto held = load(object);
    if (!type.set(held.get(), value)) return false;
    store(object, held.get());
    return true;
}

const Member* TypeInfo::find(const std::string_view wanted) const noexcept {
    for (const auto& member : members) {
        if (member.name == wanted) return &member;
    }
    for (const auto& [old_name, now] : renamed) {
        if (old_name == wanted) return find(now);
    }
    return nullptr;
}

namespace {

json5::Value number(const double value, const bool single) {
    json5::Value out;
    out.kind = json5::Kind::number;
    out.number = value;
    out.single = single;
    return out;
}

json5::Value from_value(const ValueType& type, const Value& value) {
    json5::Value out;
    const bool single = type.scalar == Scalar::f32;
    if (const auto* flag = std::get_if<bool>(&value)) {
        out.kind = json5::Kind::boolean;
        out.boolean = *flag;
    } else if (const auto* whole = std::get_if<std::int64_t>(&value)) {
        out = number(static_cast<double>(*whole), false);
    } else if (const auto* real = std::get_if<double>(&value)) {
        out = number(*real, single);
    } else if (const auto* text = std::get_if<std::string>(&value)) {
        out.kind = json5::Kind::string;
        out.string = *text;
    } else if (const auto* vector = std::get_if<Vector>(&value)) {
        out.kind = json5::Kind::array;
        for (std::size_t i = 0; i < type.arity; ++i) out.items.push_back(number((*vector)[i], single));
    }
    return out;
}

// A file's value as the type's Value; none when its shape is not one.
std::optional<Value> to_value(const ValueType& type, const json5::Value& value) {
    switch (value.kind) {
    case json5::Kind::null: return Value{};
    case json5::Kind::boolean: return Value(value.boolean);
    case json5::Kind::number: return Value(value.number);
    case json5::Kind::string: return Value(value.string);
    case json5::Kind::array: {
        if (type.kind != Kind::vector || value.items.size() != type.arity) return std::nullopt;
        Vector out{};
        for (std::size_t i = 0; i < type.arity; ++i) {
            if (!value.items[i].is_number()) return std::nullopt;
            out[i] = value.items[i].number;
        }
        return Value(out);
    }
    case json5::Kind::object: return std::nullopt;
    }
    return std::nullopt;
}

std::string expected(const ValueType& type) {
    switch (type.kind) {
    case Kind::boolean: return "true or false expected";
    case Kind::integer: return "a whole number that fits expected";
    case Kind::real: return "a number expected";
    case Kind::text:
    case Kind::asset: return "a string expected";
    case Kind::vector: return "[" + std::to_string(type.arity) + " numbers] expected";
    case Kind::choice: {
        std::string names;
        for (const auto& [value, name] : type.choices) names += (names.empty() ? "" : ", ") + name;
        return "one of " + names + " expected";
    }
    case Kind::object: return "an object's id (a whole number) or null expected";
    case Kind::list: return "an array [ ] expected";
    case Kind::structure: return "an object { } expected";
    }
    return "another value expected";
}

// Where a value is ("Light.range", "CarDoors.doors[1].open"): made into
// text only for an issue.
struct Path {
    const Path* up = nullptr;
    std::string_view name; // a member's; the type's at the top
    std::size_t index = 0; // an item's, when item
    bool item = false;

    [[nodiscard]] std::string text() const {
        std::string out = up ? up->text() : std::string();
        if (item) return out + "[" + std::to_string(index) + "]";
        return (up ? out + "." : out) + std::string(name);
    }
};

void issue(Reading& reading, const json5::Value& at, const Path& path, const std::string& what) {
    reading.issues.push_back((at.line > 0 ? at.where() + ": " : std::string()) + path.text() + ": " + what);
}

void read_into(const TypeInfo& type, void* object, const json5::Value& source, Reading& reading, const Path& path, bool top);

void read_value(const ValueType& type, void* value, const json5::Value& source, Reading& reading, const Path& path) {
    if (type.kind == Kind::structure) {
        if (!source.is_object()) return issue(reading, source, path, expected(type));
        // Nested: what it does not know is told, not kept.
        read_into(*type.structure, value, source, reading, path, false);
        return;
    }
    if (type.kind == Kind::list) {
        if (!source.is_array()) return issue(reading, source, path, expected(type));
        auto count = source.items.size();
        if (type.fixed != 0 && count > type.fixed) {
            issue(reading, source, path, "at most " + std::to_string(type.fixed) + " items: the rest left out");
            count = type.fixed;
        }
        type.resize(value, count);
        for (std::size_t i = 0; i < count; ++i) {
            const Path item{.up = &path, .name = {}, .index = i, .item = true};
            read_value(*type.element, type.item(value, i), source.items[i], reading, item);
        }
        return;
    }
    const auto given = to_value(type, source);
    if (!given || !type.set(value, *given)) issue(reading, source, path, expected(type));
}

void read_into(const TypeInfo& type, void* object, const json5::Value& source, Reading& reading, const Path& path,
               const bool top) {
    if (!source.is_object()) return issue(reading, source, path, "an object { } expected");
    for (const auto& [name, value] : source.members) {
        if (top && !reading.skip.empty() && name == reading.skip) continue;
        const auto* member = type.find(name);
        if (!member || !member->saved()) {
            if (top && reading.unknown) reading.unknown->emplace_back(name, value);
            else issue(reading, value, {.up = &path, .name = name}, "not a field of " + type.name + ": left out");
            continue;
        }
        const Path where{.up = &path, .name = member->name};
        if (!member->property) {
            read_value(member->type, member->address(object), value, reading, where);
            continue;
        }
        const auto held = member->load(object);
        read_value(member->type, held.get(), value, reading, where);
        member->store(object, held.get());
    }
}

} // namespace

json5::Value to_json5(const ValueType& type, const void* value) {
    if (type.kind == Kind::structure) return to_json5(*type.structure, value);
    if (type.kind == Kind::list) {
        json5::Value out;
        out.kind = json5::Kind::array;
        const auto count = type.size(value);
        out.items.reserve(count);
        for (std::size_t i = 0; i < count; ++i) out.items.push_back(to_json5(*type.element, type.item(value, i)));
        return out;
    }
    return from_value(type, type.get(value));
}

json5::Value to_json5(const TypeInfo& type, const void* object) {
    json5::Value out;
    out.kind = json5::Kind::object;
    out.members.reserve(type.members.size());
    for (const auto& member : type.members) {
        if (!member.saved()) continue;
        if (!member.property) {
            out.members.emplace_back(member.name, to_json5(member.type, member.address(object)));
        } else {
            const auto held = member.load(object);
            out.members.emplace_back(member.name, to_json5(member.type, held.get()));
        }
    }
    return out;
}

void from_json5(const TypeInfo& type, void* object, const json5::Value& source, Reading& reading) {
    read_into(type, object, source, reading, Path{.up = nullptr, .name = type.name}, true);
}

} // namespace openrts::reflect
