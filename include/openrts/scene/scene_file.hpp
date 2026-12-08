#pragma once

// A scene's file (docs/scene.md, "The file"): <name>.scene.json5, the
// source the editor writes, and its built form (<name>.scene.json5.orc's
// data), the one the game reads. Both hold the same tree:
//
//     { format: "openrts.scene", version: 1, objects: [
//         { id: 4503599627370517, name: "Станция", components: [ { type: "Transform", ... }, ] },
//         { id: 1125899906842701, name: "Фонарь", parent: 4503599627370517, components: [ ... ] },
//     ] }
//
// Flat, the tree by `parent`, each object before its children in the
// hierarchy's order; every field written, defaults too; one line per
// component (a long one a member per line); what is not known (a type, a
// field) kept and written back as it was.

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <openrts/core/json5.hpp>
#include <openrts/scene/scene.hpp>

namespace openrts::scene {

inline constexpr int scene_format_version = 1;

struct SaveOptions {
    // Plain JSON (MCP's): keys quoted, no comment, no comma after the last item.
    bool strict = false;
};

struct LoadResult {
    std::unique_ptr<Scene> scene;
    // Why the file did not load, with its line and column (a built one's
    // byte).
    std::string error;
    // A value of a wrong type or out of range (the default kept), a parent
    // not found (made a root), a component twice (the later left out): with
    // their places.
    std::vector<std::string> warnings;
    [[nodiscard]] bool ok() const noexcept { return scene != nullptr; }
};

// The tree both forms hold, and back.
[[nodiscard]] core::json5::Value scene_to_json5(const Scene& scene);
[[nodiscard]] LoadResult scene_from_json5(const core::json5::Value& tree, const Registry& registry);

[[nodiscard]] std::string save_scene(const Scene& scene, const SaveOptions& options = {});
[[nodiscard]] LoadResult load_scene(std::string_view text, const Registry& registry);

// The built form (reflect/binary.hpp): JSON5 → built → JSON5 gives the same text.
[[nodiscard]] std::vector<std::uint8_t> build_scene(const Scene& scene);
[[nodiscard]] LoadResult load_built_scene(std::span<const std::uint8_t> bytes, const Registry& registry);

} // namespace openrts::scene
