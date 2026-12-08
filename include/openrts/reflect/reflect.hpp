#pragma once

// The reflection: a type described once, in a function beside it that the
// type itself knows nothing of (docs/scripting.md, "The reflection";
// docs/scene.md):
//
//     void describe(reflect::Type<Light>& t) {
//         t.name("Light");
//         t.field("range", &Light::range, {.label = "Reach", .unit = "m", .min = 0.0});
//         t.choice("kind", &Light::kind, {{LightKind::cone, "cone"}, {LightKind::sphere, "sphere"}});
//         t.property("lit", &Light::lit);                  // a getter: read only
//         t.property("loads", &Cargo::loads, &Cargo::restore); // and a setter
//     }
//
// Found by its argument (put it in the type's namespace), made once by
// type_of<T>(). From it: the scene's files, JSON5 and built (to_json5,
// from_json5, reflect/binary.hpp), undo; later the editor's inspector (the
// label and unit, tr() Russian first), the Luau handles (get, set by name),
// the network's replicated fields and MCP's schemas. Fields and properties
// now; methods and events as the mods' API needs them. Not Unreal's: no code
// generator, C++ owns the objects.

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <openrts/core/json5.hpp>

namespace openrts::reflect {

// An object of the scene, by its id (0: none).
struct ObjectRef {
    std::uint64_t id = 0;
    bool operator==(const ObjectRef&) const = default;
};

// A file by its VFS path (docs/vfs.md): a model, a texture, a sound.
struct AssetPath {
    std::string path;
    bool operator==(const AssetPath&) const = default;
};

enum class Kind : std::uint8_t {
    boolean,
    integer,   // whole numbers of any width
    real,      // float, double
    text,      // std::string
    vector,    // glm vectors (2..4) and quaternions
    choice,    // an enum, by the names given
    object,    // ObjectRef
    asset,     // AssetPath
    list,      // std::vector, std::array
    structure, // a described type
};

// The width a number is kept in: how it is written (a float's with as few
// digits as read back the same float), the range a whole number must fit.
enum class Scalar : std::uint8_t { none, i8, u8, i16, u16, i32, u32, i64, u64, f32, f64 };

// What the inspector shows (the file holds only names and values). English:
// shown through tr(), each label and unit has its Russian (ui/src/text_fields.cpp).
struct Meta {
    std::string_view label;
    std::string_view unit;
    std::optional<double> min, max;
    bool colour = false;     // a vector picked as a colour
    bool replicated = false; // sent to the players (docs/scripting.md, "Replication"; later)
    std::string_view asset;  // AssetPath: the kind of asset ("model", "texture")
};

// A value as scripts, the network and the inspector pass it: none (an
// optional left empty; lists and structures are reached by their items), a
// bool, a whole number, a real, a text (a string, an asset's path, a
// choice's name), a vector (x, y, z, w: a quaternion's w last).
using Vector = std::array<double, 4>;
using Value = std::variant<std::monostate, bool, std::int64_t, double, std::string, Vector>;

struct TypeInfo;

// What a value is and how to reach it, on the value's own address.
struct ValueType {
    Kind kind = Kind::boolean;
    Scalar scalar = Scalar::none;
    std::uint8_t arity = 1;  // a vector's 2..4
    bool quaternion = false;
    bool optional = false;   // std::optional: none is null in the file
    std::vector<std::pair<std::int64_t, std::string>> choices; // a choice's values and names
    const TypeInfo* structure = nullptr;
    std::shared_ptr<const ValueType> element; // a list's items
    std::size_t fixed = 0;   // a std::array's size (0: a std::vector)

    std::function<Value(const void*)> get;          // scalars
    std::function<bool(void*, const Value&)> set;   // false: it does not fit
    std::function<std::size_t(const void*)> size;   // lists
    std::function<void(void*, std::size_t)> resize; // a std::array keeps its size
    std::function<void*(const void*, std::size_t)> item;
};

// A field (reached in the object) or a property (by its getter, and its
// setter when it has one).
struct Member {
    std::string name; // snake_case, as in the files (Luau shows it in PascalCase)
    Meta meta;
    ValueType type;
    bool property = false;
    bool read_only = false;
    std::function<void*(const void*)> address;              // a field
    std::function<std::shared_ptr<void>(const void*)> load; // a property's value, by its getter
    std::function<void(void*, void*)> store;                // given back, by its setter

    // A scalar's value (none for a list or structure).
    [[nodiscard]] Value get(const void* object) const;
    // False: read only, a list or structure, or the value does not fit.
    bool set(void* object, const Value& value) const;
    // In the files: fields, and properties with a setter.
    [[nodiscard]] bool saved() const noexcept { return !read_only; }
};

struct TypeInfo {
    std::string name;
    std::vector<Member> members;
    // An old name of a field → its name now: files written before still read.
    std::vector<std::pair<std::string, std::string>> renamed;

    // By name, or by an old name.
    [[nodiscard]] const Member* find(std::string_view name) const noexcept;
};

template <typename T>
class Type;

// T has a describe(Type<T>&) (found by its argument). A class only: Type<T>
// has members of T.
template <typename T>
concept Described = std::is_class_v<T> && requires(Type<T>& type) { describe(type); };

// T's description, made once.
template <typename T>
const TypeInfo& type_of();

namespace detail {

template <typename>
inline constexpr bool always_false = false;

template <typename T>
struct Glm {
    static constexpr bool vector = false;
    static constexpr bool quaternion = false;
};
template <glm::length_t L, typename T, glm::qualifier Q>
struct Glm<glm::vec<L, T, Q>> {
    static constexpr bool vector = true;
    static constexpr bool quaternion = false;
    static constexpr std::uint8_t arity = static_cast<std::uint8_t>(L);
    using Item = T;
};
template <typename T, glm::qualifier Q>
struct Glm<glm::qua<T, Q>> {
    static constexpr bool vector = false;
    static constexpr bool quaternion = true;
    static constexpr std::uint8_t arity = 4;
    using Item = T;
};

template <typename T>
struct List {
    static constexpr bool any = false;
};
template <typename T, typename A>
struct List<std::vector<T, A>> {
    static constexpr bool any = true;
    static constexpr std::size_t fixed = 0;
    using Item = T;
};
template <typename T, std::size_t N>
struct List<std::array<T, N>> {
    static constexpr bool any = true;
    static constexpr std::size_t fixed = N;
    using Item = T;
};

template <typename T>
struct Optional : std::false_type {};
template <typename T>
struct Optional<std::optional<T>> : std::true_type {
    using Item = T;
};

template <typename T>
constexpr Scalar scalar_of() {
    if constexpr (std::is_same_v<T, float>) return Scalar::f32;
    else if constexpr (std::is_floating_point_v<T>) return Scalar::f64;
    else if constexpr (std::is_signed_v<T>)
        return sizeof(T) == 1 ? Scalar::i8 : sizeof(T) == 2 ? Scalar::i16 : sizeof(T) == 4 ? Scalar::i32 : Scalar::i64;
    else
        return sizeof(T) == 1 ? Scalar::u8 : sizeof(T) == 2 ? Scalar::u16 : sizeof(T) == 4 ? Scalar::u32 : Scalar::u64;
}

// A whole number (or a whole real) in T's range.
template <typename T>
bool to_whole(const Value& value, T& out) {
    std::int64_t whole = 0;
    if (const auto* number = std::get_if<std::int64_t>(&value)) {
        whole = *number;
    } else if (const auto* real = std::get_if<double>(&value)) {
        if (!(*real >= -9.2233720368547758e18 && *real < 9.2233720368547758e18)) return false;
        whole = static_cast<std::int64_t>(*real);
        if (static_cast<double>(whole) != *real) return false;
    } else {
        return false;
    }
    if (!std::in_range<T>(whole)) return false;
    out = static_cast<T>(whole);
    return true;
}

bool to_real(const Value& value, double& out);

} // namespace detail

// How a value of C++ type M is reached and converted.
template <typename M>
ValueType value_type() {
    ValueType type;
    if constexpr (detail::Optional<M>::value) {
        using Item = typename detail::Optional<M>::Item;
        type = value_type<Item>();
        static_assert(!detail::List<Item>::any && !Described<Item>, "reflect: an optional holds a single value");
        type.optional = true;
        auto get = type.get;
        auto set = type.set;
        type.get = [get](const void* p) -> Value {
            const auto& held = *static_cast<const M*>(p);
            return held ? get(&*held) : Value{};
        };
        type.set = [set](void* p, const Value& value) {
            auto& held = *static_cast<M*>(p);
            if (std::holds_alternative<std::monostate>(value)) {
                held.reset();
                return true;
            }
            Item item = held.value_or(Item{});
            if (!set(&item, value)) return false;
            held = std::move(item);
            return true;
        };
    } else if constexpr (std::is_same_v<M, bool>) {
        type.kind = Kind::boolean;
        type.get = [](const void* p) -> Value { return *static_cast<const bool*>(p); };
        type.set = [](void* p, const Value& value) {
            const auto* held = std::get_if<bool>(&value);
            if (held) *static_cast<bool*>(p) = *held;
            return held != nullptr;
        };
    } else if constexpr (std::is_enum_v<M>) {
        static_assert(detail::always_false<M>, "reflect: an enum is described by choice()");
    } else if constexpr (std::is_integral_v<M>) {
        type.kind = Kind::integer;
        type.scalar = detail::scalar_of<M>();
        type.get = [](const void* p) -> Value { return static_cast<std::int64_t>(*static_cast<const M*>(p)); };
        type.set = [](void* p, const Value& value) { return detail::to_whole(value, *static_cast<M*>(p)); };
    } else if constexpr (std::is_floating_point_v<M>) {
        type.kind = Kind::real;
        type.scalar = detail::scalar_of<M>();
        type.get = [](const void* p) -> Value { return static_cast<double>(*static_cast<const M*>(p)); };
        type.set = [](void* p, const Value& value) {
            double real = 0.0;
            if (!detail::to_real(value, real)) return false;
            *static_cast<M*>(p) = static_cast<M>(real);
            return true;
        };
    } else if constexpr (std::is_same_v<M, std::string> || std::is_same_v<M, AssetPath>) {
        type.kind = std::is_same_v<M, std::string> ? Kind::text : Kind::asset;
        type.get = [](const void* p) -> Value {
            if constexpr (std::is_same_v<M, std::string>) return *static_cast<const M*>(p);
            else return static_cast<const M*>(p)->path;
        };
        type.set = [](void* p, const Value& value) {
            const auto* held = std::get_if<std::string>(&value);
            if (!held) return false;
            if constexpr (std::is_same_v<M, std::string>) *static_cast<M*>(p) = *held;
            else static_cast<M*>(p)->path = *held;
            return true;
        };
    } else if constexpr (std::is_same_v<M, ObjectRef>) {
        type.kind = Kind::object;
        type.scalar = Scalar::u64;
        type.get = [](const void* p) -> Value { return static_cast<std::int64_t>(static_cast<const M*>(p)->id); };
        type.set = [](void* p, const Value& value) {
            if (std::holds_alternative<std::monostate>(value)) {
                static_cast<M*>(p)->id = 0;
                return true;
            }
            return detail::to_whole(value, static_cast<M*>(p)->id);
        };
    } else if constexpr (detail::Glm<M>::vector || detail::Glm<M>::quaternion) {
        using Item = typename detail::Glm<M>::Item;
        constexpr std::uint8_t arity = detail::Glm<M>::arity;
        type.kind = Kind::vector;
        type.scalar = detail::scalar_of<Item>();
        type.arity = arity;
        type.quaternion = detail::Glm<M>::quaternion;
        type.get = [](const void* p) -> Value {
            const auto& held = *static_cast<const M*>(p);
            Vector out{};
            if constexpr (detail::Glm<M>::quaternion) {
                out = {held.x, held.y, held.z, held.w};
            } else {
                for (glm::length_t i = 0; i < static_cast<glm::length_t>(arity); ++i) out[static_cast<std::size_t>(i)] = held[i];
            }
            return out;
        };
        type.set = [](void* p, const Value& value) {
            const auto* given = std::get_if<Vector>(&value);
            if (!given) return false;
            auto& held = *static_cast<M*>(p);
            if constexpr (detail::Glm<M>::quaternion) {
                held.x = static_cast<Item>((*given)[0]);
                held.y = static_cast<Item>((*given)[1]);
                held.z = static_cast<Item>((*given)[2]);
                held.w = static_cast<Item>((*given)[3]);
            } else {
                for (glm::length_t i = 0; i < static_cast<glm::length_t>(arity); ++i)
                    held[i] = static_cast<Item>((*given)[static_cast<std::size_t>(i)]);
            }
            return true;
        };
    } else if constexpr (detail::List<M>::any) {
        using Item = typename detail::List<M>::Item;
        static_assert(!std::is_same_v<Item, bool>, "reflect: std::vector<bool> has no items to point at");
        type.kind = Kind::list;
        type.fixed = detail::List<M>::fixed;
        type.element = std::make_shared<const ValueType>(value_type<Item>());
        type.size = [](const void* p) { return static_cast<const M*>(p)->size(); };
        type.resize = [](void* p, const std::size_t count) {
            if constexpr (detail::List<M>::fixed == 0) static_cast<M*>(p)->resize(count);
            else (void)p, (void)count;
        };
        type.item = [](const void* p, const std::size_t i) -> void* {
            return const_cast<Item*>(&(*static_cast<const M*>(p))[i]);
        };
    } else if constexpr (Described<M>) {
        type.kind = Kind::structure;
        type.structure = &type_of<M>();
    } else {
        static_assert(detail::always_false<M>, "reflect: a type of field not known (a struct needs its describe())");
    }
    return type;
}

// An enum's values by the names given (written by name, read by name or number).
template <typename E>
ValueType choice_type(std::vector<std::pair<std::int64_t, std::string>> names) {
    using U = std::underlying_type_t<E>;
    ValueType type;
    type.kind = Kind::choice;
    type.scalar = detail::scalar_of<U>();
    type.choices = names;
    type.get = [names](const void* p) -> Value {
        const auto held = static_cast<std::int64_t>(static_cast<U>(*static_cast<const E*>(p)));
        for (const auto& [value, name] : names) {
            if (value == held) return name;
        }
        return held;
    };
    type.set = [names](void* p, const Value& value) {
        if (const auto* name = std::get_if<std::string>(&value)) {
            for (const auto& [number, known] : names) {
                if (known != *name) continue;
                *static_cast<E*>(p) = static_cast<E>(static_cast<U>(number));
                return true;
            }
            return false;
        }
        U number{};
        if (!detail::to_whole(value, number)) return false;
        *static_cast<E*>(p) = static_cast<E>(number);
        return true;
    };
    return type;
}

// What describe() is given: adds T's members in the order they are shown and
// written.
template <typename T>
class Type {
public:
    explicit Type(TypeInfo& info) : info_(info) {}

    void name(const std::string_view name) { info_.name = name; }

    template <typename M>
    void field(const std::string_view name, M T::*pointer, const Meta& meta = {}) {
        auto& member = add(name, meta);
        member.type = value_type<M>();
        member.address = [pointer](const void* object) -> void* {
            return const_cast<M*>(&(static_cast<const T*>(object)->*pointer));
        };
    }

    template <typename E>
    void choice(const std::string_view name, E T::*pointer,
                std::initializer_list<std::pair<std::type_identity_t<E>, std::string_view>> names, const Meta& meta = {}) {
        static_assert(std::is_enum_v<E>, "reflect: choice() is for an enum");
        std::vector<std::pair<std::int64_t, std::string>> list;
        for (const auto& [value, label] : names)
            list.emplace_back(static_cast<std::int64_t>(static_cast<std::underlying_type_t<E>>(value)), std::string(label));
        auto& member = add(name, meta);
        member.type = choice_type<E>(std::move(list));
        member.address = [pointer](const void* object) -> void* {
            return const_cast<E*>(&(static_cast<const T*>(object)->*pointer));
        };
    }

    // Read only: a getter (a member function or anything callable with a
    // const T&).
    template <typename Getter>
    void property(const std::string_view name, Getter getter, const Meta& meta = {}) {
        using V = std::remove_cvref_t<std::invoke_result_t<Getter, const T&>>;
        auto& member = add(name, meta);
        member.type = value_type<V>();
        member.property = true;
        member.read_only = true;
        member.load = [getter](const void* object) -> std::shared_ptr<void> {
            return std::make_shared<V>(std::invoke(getter, *static_cast<const T*>(object)));
        };
    }

    // A getter and a setter (given the value, moved).
    template <typename Getter, typename Setter>
    void property(const std::string_view name, Getter getter, Setter setter, const Meta& meta = {}) {
        using V = std::remove_cvref_t<std::invoke_result_t<Getter, const T&>>;
        property(name, getter, meta);
        auto& member = info_.members.back();
        member.read_only = false;
        member.store = [setter](void* object, void* value) {
            std::invoke(setter, *static_cast<T*>(object), std::move(*static_cast<V*>(value)));
        };
    }

    // A field renamed: files with the old name still read.
    void renamed(const std::string_view old_name, const std::string_view name) {
        info_.renamed.emplace_back(std::string(old_name), std::string(name));
    }

private:
    Member& add(const std::string_view name, const Meta& meta) {
        auto& member = info_.members.emplace_back();
        member.name = name;
        member.meta = meta;
        return member;
    }

    TypeInfo& info_;
};

template <typename T>
const TypeInfo& type_of() {
    static_assert(Described<T>, "reflect: no describe(reflect::Type<T>&) for this type");
    static const TypeInfo info = [] {
        TypeInfo made;
        Type<T> type(made);
        describe(type);
        return made;
    }();
    return info;
}

// The files' side: a described object as a JSON5 object of its saved
// members in their order (fields, properties with a setter); a float's
// numbers marked single.
[[nodiscard]] core::json5::Value to_json5(const TypeInfo& type, const void* object);
[[nodiscard]] core::json5::Value to_json5(const ValueType& type, const void* value);

struct Reading {
    // What was wrong, with its place ("line 3, column 7: Light.range: a
    // number expected"); the member keeps what it had (its default).
    std::vector<std::string> issues;
    // The members the type does not know (a newer build's), kept as they
    // were when given; an issue otherwise.
    std::vector<std::pair<std::string, core::json5::Value>>* unknown = nullptr;
    // A member that is not the type's (a component's "type").
    std::string_view skip;
};

// Reads a JSON5 object into a described object: a member missing keeps what
// it has.
void from_json5(const TypeInfo& type, void* object, const core::json5::Value& source, Reading& reading);

// A typed view of type_of<T>() for the common case.
template <typename T>
[[nodiscard]] core::json5::Value to_json5(const T& object) {
    return to_json5(type_of<T>(), &object);
}
template <typename T>
void from_json5(T& object, const core::json5::Value& source, Reading& reading) {
    from_json5(type_of<T>(), &object, source, reading);
}

} // namespace openrts::reflect
