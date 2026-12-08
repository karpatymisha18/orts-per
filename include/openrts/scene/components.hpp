#pragma once

// The scene's own components besides the Transform (docs/scene.md; the
// editor's 2.1): a model, a light, a converted MSTS object's link. More come
// with their stages (Forest, Transfer, the MSTS kinds: the converter, 2.5).

#include <cstdint>

#include <openrts/scene/scene.hpp>

namespace openrts::scene {

struct Model;
struct Light;
struct MstsLink;
void describe(reflect::Type<Model>& type);
void describe(reflect::Type<Light>& type);
void describe(reflect::Type<MstsLink>& type);

// Any imported model (a .s, later a glTF): one representation of
// openRTS's own (docs/assets.md).
struct Model final : ComponentOf<Model> {
    AssetPath file;
};

enum class LightKind : std::uint8_t { cone, sphere };

// A lamp: a cone or a point (the renderer's lamps, docs/inspector.md).
struct Light final : ComponentOf<Light> {
    glm::vec3 colour{1.0f};
    float intensity = 1.0f;
    float range = 25.0f;      // m
    float half_angle = 30.0f; // degrees, a cone's
    LightKind kind = LightKind::cone;
};

// A converted MSTS object's place in the original (its .w's tile and UiD):
// the raw track database, .rtsdb and the junctions' animation refer to it.
struct MstsLink final : ComponentOf<MstsLink> {
    std::int32_t tile_x{};
    std::int32_t tile_z{};
    std::uint32_t uid{};
};

// Transform, Model, Light, MstsLink.
void register_scene_components(Registry& registry);

} // namespace openrts::scene
