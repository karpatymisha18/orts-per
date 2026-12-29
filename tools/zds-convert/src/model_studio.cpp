#include "model_studio.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <array>
#include <fstream>
#include <iterator>
#include <string_view>
#include <utility>

#include <openrts/assets/gltf_import.hpp>
#include <openrts/formats/zds_scenery.hpp>

#include "omsi_import.hpp"
#include "shape_writer.hpp"

namespace openrts::zds {
namespace fs = std::filesystem;
namespace {

std::optional<std::string> read_uri(const fs::path& folder, std::string_view uri) {
    if (uri.empty()) return std::nullopt;
    const fs::path relative = fs::u8path(uri.begin(), uri.end());
    if (relative.is_absolute()) return std::nullopt;
    for (const auto& part : relative)
        if (part == "..") return std::nullopt;
    std::ifstream input(folder / relative, std::ios::binary);
    if (!input) return std::nullopt;
    return std::string(std::istreambuf_iterator<char>(input), {});
}

// NodeMatrix stores the three basis columns and translation in MSTS's
// 3x4 row-vector layout. Apply the node, then each ancestor: glTF's global
// transform is parent * local for column vectors, which is this same order
// when a point is successively transformed from the leaf toward the root.
bool transform_position(const assets::Model& model, std::int32_t node,
                        std::array<float, 3>& position) {
    std::size_t traversed = 0;
    while (node >= 0) {
        if (static_cast<std::size_t>(node) >= model.nodes.size()
            || static_cast<std::size_t>(node) >= model.parents.size()
            || ++traversed > model.nodes.size()) return false;
        const auto& m = model.nodes[static_cast<std::size_t>(node)].values;
        const auto p = position;
        position = {
            m[0] * p[0] + m[3] * p[1] + m[6] * p[2] + m[9],
            m[1] * p[0] + m[4] * p[1] + m[7] * p[2] + m[10],
            m[2] * p[0] + m[5] * p[1] + m[8] * p[2] + m[11]};
        const auto parent = model.parents[static_cast<std::size_t>(node)];
        if (parent >= node) return false; // importer order is parents before children
        node = parent;
    }
    return true;
}

} // namespace

ModelStudioResult export_gltf_shape(const fs::path& source, const fs::path& output_folder,
                                    const std::string& requested_name, const float scale) {
    ModelStudioResult result;
    if (scale <= 0.0f || !std::isfinite(scale)) {
        result.error = "scale must be a finite number greater than zero";
        return result;
    }
    if (requested_name.find_first_of("/\\\\") != std::string::npos || requested_name == "." || requested_name == "..") {
        result.error = "shape name must be a file name without folder separators";
        return result;
    }

    std::ifstream input(source, std::ios::binary);
    if (!input) {
        result.error = "cannot open input model: " + source.string();
        return result;
    }
    const std::string bytes(std::istreambuf_iterator<char>(input), {});
    if (bytes.empty()) {
        result.error = "input model is empty";
        return result;
    }

    const auto imported = assets::import_gltf(
        bytes, source.filename().string(),
        [&](const std::string_view uri) { return read_uri(source.parent_path(), uri); },
        {.scale = scale, .mirror_z = true});
    if (!imported.model.ok()) {
        result.error = imported.model.error.empty() ? "glTF importer returned an invalid model" : imported.model.error;
        return result;
    }
    const auto& model = imported.model;
    if (model.draws.empty()) {
        result.error = "the model contains no triangle draws";
        return result;
    }

    // The MSTS writer currently emits one MAIN matrix and no node hierarchy.
    // Flatten each draw's complete node transform into its vertices. This
    // makes the static pose geometrically correct without pretending that
    // animated pivots can be represented by this writer yet.
    for (const auto& draw : model.draws) {
        if (draw.level != 0) continue;
        if (draw.node < -1 || (draw.node >= 0
            && (static_cast<std::size_t>(draw.node) >= model.nodes.size()
                || static_cast<std::size_t>(draw.node) >= model.parents.size()))) {
            result.error = "the model contains an invalid node hierarchy";
            return result;
        }
        std::int32_t node = draw.node;
        std::size_t traversed = 0;
        while (node >= 0) {
            if (static_cast<std::size_t>(node) >= model.nodes.size()
                || static_cast<std::size_t>(node) >= model.parents.size()
                || ++traversed > model.nodes.size()
                || model.parents[static_cast<std::size_t>(node)] >= node) {
                result.error = "the model contains an invalid or cyclic node hierarchy";
                return result;
            }
            node = model.parents[static_cast<std::size_t>(node)];
        }
    }

    formats::ZdsModel static_model;
    for (const auto& draw : model.draws) {
        if (draw.level != 0) continue;
        if (draw.index_count % 3 != 0 || draw.first_index > model.indices.size()
            || draw.index_count > model.indices.size() - draw.first_index) {
            result.error = "the model has an invalid triangle index range";
            return result;
        }
        formats::ZdsMesh mesh;
        for (std::uint32_t at = draw.first_index; at < draw.first_index + draw.index_count; at += 3) {
            std::array<std::uint32_t, 3> face{};
            std::array<std::uint32_t, 3> uv_face{};
            for (std::uint32_t corner = 0; corner < 3; ++corner) {
                const auto index = model.indices[at + corner];
                if (index >= model.vertices.size()) {
                    result.error = "the model contains an out-of-range vertex index";
                    return result;
                }
                const auto& vertex = model.vertices[index];
                std::array<float, 3> position{vertex.position[0], vertex.position[1], vertex.position[2]};
                if (!transform_position(model, draw.node, position)) {
                    result.error = "the model contains an invalid node hierarchy";
                    return result;
                }
                const auto local = static_cast<std::uint32_t>(mesh.vertices.size());
                face[corner] = local;
                uv_face[corner] = static_cast<std::uint32_t>(mesh.uvs.size());
                // Node transforms are applied in model space; shape_writer
                // then converts ZDS (X, Z, Y) to MSTS (X, Y, Z).
                mesh.vertices.push_back({position[0], position[2], position[1]});
                mesh.uvs.push_back({vertex.uv[0], vertex.uv[1]});
            }
            mesh.faces.push_back(face);
            mesh.uv_faces.push_back(uv_face);
        }
        if (!mesh.faces.empty()) static_model.meshes.push_back(std::move(mesh));
    }

    if (static_model.meshes.empty()) {
        result.error = "the nearest LOD contains no triangles";
        return result;
    }

    ShapeOptions options;
    options.smooth = true;
    options.packed = true;
    options.distance = model.level_distances.empty() ? 2000.0 : model.level_distances.front();
    const std::string name = requested_name.empty() ? source.stem().string() : requested_name;
    const auto written = write_shape(static_model, options, output_folder, name);
    if (!written.ok()) {
        result.error = written.error;
        return result;
    }

    result.shape = output_folder / fs::u8path(name + ".s");
    result.vertices = written.vertices;
    result.triangles = written.triangles;
    result.warnings = imported.warnings;
    result.warnings.push_back("Node hierarchy transforms are baked into the exported static geometry.");
    result.warnings.push_back("MVP limitation: materials and texture images are not exported yet; the .S is untextured.");
    if (!model.animations.empty())
        result.warnings.push_back("MVP limitation: animations and moving pivots (including BarrierPivot) are not preserved; this export is a static pose.");
    if (std::any_of(model.draws.begin(), model.draws.end(), [](const assets::Draw& draw) { return draw.level != 0; }))
        result.warnings.push_back("Only the nearest LOD (level 0) was exported.");
    return result;
}


ModelStudioResult export_omsi_shape(const fs::path& source, const fs::path& output_folder,
                                    const std::string& requested_name, const float scale) {
    ModelStudioResult result;
    if (requested_name.find_first_of("/\\\\") != std::string::npos || requested_name == "." || requested_name == "..") {
        result.error = "shape name must be a file name without folder separators";
        return result;
    }
    auto imported = import_omsi_model(source, scale);
    if (!imported.ok()) {
        result.error = imported.error;
        return result;
    }
    ShapeOptions options;
    options.smooth = true; // O3D vertex normals are currently approximated from geometry.
    options.packed = true;
    options.distance = 2000.0;
    const std::string name = requested_name.empty() ? source.stem().string() : requested_name;
    const auto written = write_shape(imported.model, options, output_folder, name);
    if (!written.ok()) {
        result.error = written.error;
        return result;
    }
    result.shape = output_folder / fs::u8path(name + ".s");
    result.vertices = written.vertices;
    result.triangles = written.triangles;
    result.warnings = std::move(imported.warnings);
    result.warnings.push_back("OMSI vertex normals are regenerated from geometry; original per-vertex normals are not yet preserved.");
    return result;
}

} // namespace openrts::zds
