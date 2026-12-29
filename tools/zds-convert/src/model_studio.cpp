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

bool identity(const assets::NodeMatrix& node) {
    constexpr std::array<float, 12> expected{1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    for (std::size_t i = 0; i < expected.size(); ++i)
        if (std::abs(node.values[i] - expected[i]) > 1e-5f) return false;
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

    // The first milestone writes static geometry. A non-identity node needs
    // the hierarchy-aware writer; fail instead of flattening it incorrectly.
    for (const auto& draw : model.draws) {
        if (draw.level != 0) continue;
        for (std::int32_t node = draw.node; node >= 0;) {
            if (static_cast<std::size_t>(node) >= model.nodes.size() || static_cast<std::size_t>(node) >= model.parents.size()) {
                result.error = "the model contains an invalid node hierarchy";
                return result;
            }
            const auto& current = model.nodes[static_cast<std::size_t>(node)];
            if (!identity(current)) {
                result.error = "this first exporter accepts applied transforms only; node '" + current.name +
                               "' or one of its parents has a transform. Apply transforms in Blender/3ds Max and export again.";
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
                const auto local = static_cast<std::uint32_t>(mesh.vertices.size());
                face[corner] = local;
                uv_face[corner] = static_cast<std::uint32_t>(mesh.uvs.size());
                // shape_writer converts ZDS (X, Z, Y) to MSTS (X, Y, Z).
                mesh.vertices.push_back({vertex.position[0], vertex.position[2], vertex.position[1]});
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
    result.warnings.push_back("MVP limitation: materials and texture images are not exported yet; the .S is untextured.");
    if (!model.animations.empty())
        result.warnings.push_back("MVP limitation: model animations are not exported yet.");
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
