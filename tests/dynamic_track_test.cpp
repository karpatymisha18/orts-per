// Dynamic track: a world file's Dyntrack read (formats/route_world) and a
// piece of track bent along its sections (renderer dynamic_track_shape).

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>

#include <openrts/assets/msts_shape_import.hpp>
#include <openrts/core/installation.hpp>
#include <openrts/core/vfs.hpp>
#include <openrts/formats/route_world.hpp>
#include <openrts/renderer/model_assets.hpp>
#include <openrts/formats/track_sections.hpp>

#include "../renderer/src/dynamic_track_shape.hpp"

namespace {

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        ++failures;
        std::cerr << "FAILED: " << what << "\n";
    }
}

bool near(const double a, const double b, const double tolerance = 1e-3) { return std::abs(a - b) <= tolerance; }

const char* world_text = R"(SIMISA@@@@@@@@@@JINX0w0t______

Tr_Worldfile (
	Dyntrack (
		UiD ( 7 )
		TrackSections (
			TrackSection ( SectionCurve ( 0 ) 40001 30 0 )
			TrackSection ( SectionCurve ( 1 ) 40002 1.5707963 50 )
			TrackSection ( SectionCurve ( 0 ) 4294967295 0 0 )
			TrackSection ( SectionCurve ( 1 ) 4294967295 0 0 )
			TrackSection ( SectionCurve ( 0 ) 4294967295 0 0 )
		)
		SectionIdx ( 40000 )
		Elevation ( 0.01 )
		CollideFlags ( 39 )
		StaticFlags ( 00100000 )
		Position ( 10 20 30 )
		QDirection ( 0 0 0 1 )
		VDbId ( 4294967295 )
	)
)
)";

} // namespace

int main(int argc, char** argv) {
    using namespace openrts;
    if (argc > 3 && std::string(argv[1]) == "--load") {
        // --load <installation> <shape...>: each loaded as the route streamer
        // loads it (a dynamic track: <world file>.<UiD>.dyntrack), timed.
        core::Vfs vfs;
        const std::filesystem::path root(std::u8string(reinterpret_cast<const char8_t*>(argv[2])));
        core::mount_installation(vfs, root, core::load_installation_config(root));
        for (int i = 3; i < argc; ++i) {
            const auto path = core::VirtualPath::parse(argv[i]);
            if (!path) continue;
            const auto start = std::chrono::steady_clock::now();
            const auto asset = renderer::load_model_asset(vfs, *path, {}, nullptr, {});
            const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            std::size_t pixels = 0;
            for (const auto& texture : asset.textures)
                if (texture.image) pixels += static_cast<std::size_t>(texture.image->width) * texture.image->height;
            std::cout << argv[i] << ": " << (asset.ok() ? "ok" : asset.error) << ", " << asset.model.vertices.size() << " vertices, "
                      << asset.model.indices.size() / 3 << " triangles, " << asset.textures.size() << " textures (" << pixels / 1024
                      << " K pixels), " << ms << " ms\n";
        }
        return 0;
    }
    if (argc > 1) {
        // A world file given: its dynamic tracks listed (a check by hand).
        const auto given = formats::load_world_tile(std::filesystem::path(argv[1]));
        std::cout << argv[1] << ": " << (given.ok() ? "read" : given.error) << ", " << given.objects.size() << " objects\n";
        for (const auto& object : given.objects) {
            if (object.kind != formats::WorldObjectKind::dynamic_track) continue;
            std::cout << "  Dyntrack " << object.uid << ": " << object.dynamic_track.size() << " sections at " << object.position.x << " "
                      << object.position.y << " " << object.position.z << "\n";
        }
        return 0;
    }
    const auto tile = formats::parse_world_tile(world_text, "w-000001+000002.w");
    check(tile.ok(), "the world file reads: " + tile.error);
    const formats::WorldObjectPlacement* track = nullptr;
    for (const auto& object : tile.objects)
        if (object.kind == formats::WorldObjectKind::dynamic_track) track = &object;
    check(track != nullptr, "a Dyntrack object");
    if (!track) {
        std::cerr << tile.objects.size() << " objects\n";
        return 1;
    }
    check(track->uid == 7, "its UiD");
    check(track->dynamic_track.size() == 2, "two used sections (the unused ones dropped): " + std::to_string(track->dynamic_track.size()));
    if (track->dynamic_track.size() == 2) {
        check(!track->dynamic_track[0].curved && near(track->dynamic_track[0].length(), 30.0), "a 30 m straight");
        check(track->dynamic_track[1].curved && near(track->dynamic_track[1].a, 1.5707963) && near(track->dynamic_track[1].b, 50.0),
              "a quarter circle of 50 m to the right");
        check(track->dynamic_track[1].section == 40002, "its TrackSection number");
    }
    check(near(track->elevation, 0.01), "Elevation");

    // The route's own sections in MSTS's dynamic-track form, beside a global one.
    const auto library = formats::parse_track_sections(R"(SIMISA@@@@@@@@@@JINX0T0t______
TrackSections ( 2
	TrackSection ( SectionCurve ( 0 ) 40001 30 0 )
	TrackSection ( SectionCurve ( 1 ) 40002 -0.5 60 )
	TrackSection ( 7
		SectionSize ( 1.5 10 )
	)
)
SectionIdx ( 1
	TrackPath ( 40000 2 40001 40002 )
)
)");
    const auto* straight = library.section(40001);
    const auto* curve = library.section(40002);
    check(straight && !straight->curved && near(straight->length, 30.0), "a route straight of 30 m");
    check(curve && curve->curved && near(curve->radius, 60.0) && near(curve->angle_degrees, -28.6479, 1e-3) && near(curve->length, 30.0, 1e-3),
          "a route curve of 60 m, -0.5 rad");
    check(library.section(7) && near(library.section(7)->length, 10.0), "a global-form section beside them");
    check(near(track->position.x, 10.0) && near(track->position.z, 30.0), "its position");

    // A piece of track: one quad 2 m wide, 20 m long along +z, its v along z.
    formats::ShapeModel piece;
    const auto vertex = [](float x, float y, float z, float u, float v) {
        formats::ShapeMeshVertex out;
        out.position[0] = x;
        out.position[1] = y;
        out.position[2] = z;
        out.uv[0] = u;
        out.uv[1] = v;
        out.normal[1] = 1.0f;
        return out;
    };
    piece.vertices = {vertex(-1, 0, 0, 0, 0), vertex(1, 0, 0, 1, 0), vertex(1, 0, 20, 1, 1), vertex(-1, 0, 20, 0, 1)};
    piece.indices = {0, 1, 2, 0, 2, 3};
    formats::ShapeMatrix node;
    const float identity[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    std::copy(std::begin(identity), std::end(identity), node.values);
    piece.matrices = {node};
    piece.hierarchy = {-1};
    piece.primitive_states.resize(1);
    piece.draws = {{.first_index = 0, .index_count = 6, .primitive_state_index = 0, .matrix_index = 0, .level = 0}};

    const auto bent = renderer::bend_dynamic_track(assets::import_msts_shape(piece), track->dynamic_track, 20.0f, 5.0f);
    check(bent.ok(), "the piece bends: " + bent.error);
    // 30 m + a quarter circle of 50 m (78.54 m): the line ends 50 m to the
    // right of x 0 and 80 m on, running along +x.
    double far_x = -1e9, far_z = -1e9;
    bool off_line = false;
    for (const auto& v : bent.vertices) {
        far_x = (std::max)(far_x, static_cast<double>(v.position[0]));
        far_z = (std::max)(far_z, static_cast<double>(v.position[2]));
        // Every vertex within the piece's 2 m across the centre line (the
        // cuts every 5 m put some on the quad's diagonal): on the straight
        // |x| <= 1; on the arc (centre at (50, 30)) 49..51 m from the centre.
        const double x = v.position[0], z = v.position[2];
        bool fits = false;
        if (z <= 30.0 + 1e-3) fits = std::abs(x) <= 1.0 + 1e-3;
        const double r = std::hypot(x - 50.0, z - 30.0);
        if (z >= 30.0 - 1e-3 && x >= -1.01) fits = fits || (r >= 49.0 - 0.02 && r <= 51.0 + 0.02);
        if (!fits) std::cerr << "  off: " << x << " " << v.position[1] << " " << z << " (r " << r << ")\n";
        off_line = off_line || !fits;
    }
    check(!off_line, "every vertex 1 m off the centre line");
    check(near(far_z, 81.0, 0.05), "the far end of the arc 81 m on (50 m radius + 1 m): " + std::to_string(far_z));
    check(near(far_x, 50.0, 0.05), "and 50 m to the right: " + std::to_string(far_x));
    // 108.54 m: five whole pieces and a cut one, each cut every 5 m.
    check(bent.indices.size() / 3 >= 2u * 21u, "cut every 5 m: " + std::to_string(bent.indices.size() / 3) + " triangles");
    check(bent.draws.size() == 1 && bent.nodes.size() == 1, "one draw, one node");

    if (failures) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "dynamic track: all checks passed\n";
    return 0;
}
