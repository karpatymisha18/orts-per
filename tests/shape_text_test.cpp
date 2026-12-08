// Text shapes are transcoded into the binary token stream and parsed by the
// binary reader (formats/src/shape_text.cpp).
#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include <openrts/formats/cab_description.hpp>
#include <openrts/formats/shape_binary.hpp>
#include <openrts/formats/shape_file.hpp>
#include <openrts/formats/shape_override.hpp>
#include <openrts/formats/shape_description.hpp>

namespace {

int failures = 0;

void check(const bool condition, const char* what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

// UTF-16LE with a BOM, as MSTS tools write text shapes.
std::string utf16_file(const std::string& text) {
    std::string bytes = "\xFF\xFE";
    for (const char character : text) {
        bytes.push_back(character);
        bytes.push_back('\0');
    }
    return bytes;
}

// One quad textured with image 0, one triangle without UVs, a labelled child
// matrix with a 2-key animation, comments and blocks the reader ignores, and a
// wrong `points` count (counts are recomputed).
const char* const quad_shape = R"(SIMISA@@@@@@@@@@JINX0s1t______

shape (
	shape_header ( 00000000 00000000 )
	volumes ( 1 vol_sphere ( vector ( 0 0 0 ) 2 ) )
	shader_names ( 1 named_shader ( TexDiff ) )
	texture_filter_names ( 1 named_filter_mode ( MipLinear ) )
	points ( 5
		point ( -1 0 -1 ) point ( 1 0 -1 ) point ( 1 0 1 ) point ( -1 0 1 )
		point ( 0 2 0 ) point ( 0 3 0 )
	)
	uv_points ( 4 uv_point ( 0 0 ) uv_point ( 1 0 ) uv_point ( 1 1 ) uv_point ( 0 1 ) )
	normals ( 1 vector ( 0 1 0 ) )
	sort_vectors ( 0 )
	colours ( 0 )
	matrices ( 2
		matrix MAIN ( 1 0 0 0 1 0 0 0 1 0 13.5 0 )
		matrix DOOR_A ( 1 0 0 0 1 0 0 0 1 0.5 0 0 )
	)
	images ( 1 image ( "brick wall.ace" ) )
	textures ( 1 texture ( 0 0 -3 ff000000 ) )
	light_materials ( 0 )
	light_model_cfgs ( 1 light_model_cfg ( 00000000 uv_ops ( 1 uv_op_copy ( 1 0 ) ) ) )
	vtx_states ( 2
		vtx_state ( 00000000 0 -5 0 00000002 )
		vtx_state ( 00000000 1 -5 0 00000002 )
	)
	prim_states ( 2
		prim_state Textured ( 00000000 0 tex_idxs ( 1 0 ) 0 0 0 0 1 )
		prim_state Plain ( 00000000 0 tex_idxs ( 0 ) 0 1 0 0 1 )
	)
	lod_controls ( 1
		lod_control (
			distance_levels_header ( 100 )
			distance_levels ( 1
				distance_level (
					distance_level_header (
						dlevel_selection ( 2000 )
						hierarchy ( 2 -1 0 )
					)
					sub_objects ( 1
						sub_object (
							sub_object_header ( 00000400 -1 -1 000001d2 000001c4
								geometry_info ( 1 1 0 3 0 0 1 0 0 0
									geometry_nodes ( 1 geometry_node ( 1 0 0 0 0 cullable_prims ( 1 1 3 ) ) )
									geometry_node_map ( 1 0 )
								)
								subobject_shaders ( 1 0 )
								subobject_light_cfgs ( 1 0 ) 0
							)
							vertices ( 7
								vertex ( 00000000 0 0 ffffffff ff000000 vertex_uvs ( 1 0 ) )
								vertex ( 00000000 1 0 ffffffff ff000000 vertex_uvs ( 1 1 ) )
								vertex ( 00000000 2 0 ffffffff ff000000 vertex_uvs ( 1 2 ) )
								vertex ( 00000000 3 0 ffffffff ff000000 vertex_uvs ( 1 3 ) )
								vertex ( 00000000 4 0 ffffffff ff000000 vertex_uvs ( 0 ) )
								vertex ( 00000000 5 0 ffffffff ff000000 vertex_uvs ( 0 ) )
								vertex ( 00000000 2 0 ffffffff ff000000 vertex_uvs ( 0 ) )
							)
							vertex_sets ( 1 vertex_set ( 0 0 7 ) )
							primitives ( 4
								prim_state_idx ( 0 )
								indexed_trilist (
									vertex_idxs ( 6 0 1 2 0 2 3 )
									normal_idxs ( 2 0 3 0 3 )
									flags ( 2 00000000 00000000 )
								)
								prim_state_idx ( 1 )
								indexed_trilist (
									vertex_idxs ( 3 4 5 6 )
									normal_idxs ( 1 0 3 )
									flags ( 1 00000000 )
								)
							)
						)
					)
				)
			)
		)
	)
	animations ( 1
		animation ( 2 30
			anim_nodes ( 2
				anim_node MAIN ( controllers ( 0 ) )
				anim_node DOOR_A (
					controllers ( 2
						tcb_rot ( 2
							tcb_key ( 0 0 0 0 1 0 0 0 0 0 )
							slerp_rot ( 2 0 0.7071068 0 0.7071068 )
						)
						linear_pos ( 2 linear_key ( 0 0.5 0 0 ) linear_key ( 2 0.5 1 0 ) )
					)
				)
			)
		)
	)
)
)";

bool near(const double a, const double b, const double within = 1e-5) { return std::abs(a - b) < within; }

// Two distance levels, 600 and 1100 m (as Kuban's g2wide2.S): one triangle
// each.
const char* const two_level_shape = R"(SIMISA@@@@@@@@@@JINX0s1t______

shape (
	shape_header ( 00000000 00000000 )
	volumes ( 1 vol_sphere ( vector ( 0 0 0 ) 2 ) )
	shader_names ( 1 named_shader ( TexDiff ) )
	texture_filter_names ( 1 named_filter_mode ( MipLinear ) )
	points ( 3 point ( 0 0 0 ) point ( 1 0 0 ) point ( 0 1 0 ) )
	uv_points ( 1 uv_point ( 0 0 ) )
	normals ( 1 vector ( 0 0 1 ) )
	sort_vectors ( 0 )
	colours ( 0 )
	matrices ( 1 matrix MAIN ( 1 0 0 0 1 0 0 0 1 0 0 0 ) )
	images ( 1 image ( a.ace ) )
	textures ( 1 texture ( 0 0 0 ff000000 ) )
	light_materials ( 0 )
	light_model_cfgs ( 1 light_model_cfg ( 00000000 uv_ops ( 1 uv_op_copy ( 1 0 ) ) ) )
	vtx_states ( 1 vtx_state ( 00000000 0 -5 0 00000002 ) )
	prim_states ( 1 prim_state ( 00000000 0 tex_idxs ( 1 0 ) 0 0 0 0 1 ) )
	lod_controls ( 1
		lod_control (
			distance_levels_header ( 0 )
			distance_levels ( 2
				distance_level (
					distance_level_header ( dlevel_selection ( 600 ) hierarchy ( 1 -1 ) )
					sub_objects ( 1 sub_object (
						sub_object_header ( 00000400 -1 -1 000001d2 000001c4
							geometry_info ( 1 1 0 3 0 0 1 0 0 0
								geometry_nodes ( 1 geometry_node ( 1 0 0 0 0 cullable_prims ( 1 1 3 ) ) )
								geometry_node_map ( 1 0 ) )
							subobject_shaders ( 1 0 ) subobject_light_cfgs ( 1 0 ) 0 )
						vertices ( 3
							vertex ( 00000000 0 0 ffffffff ff000000 vertex_uvs ( 1 0 ) )
							vertex ( 00000000 1 0 ffffffff ff000000 vertex_uvs ( 1 0 ) )
							vertex ( 00000000 2 0 ffffffff ff000000 vertex_uvs ( 1 0 ) ) )
						vertex_sets ( 1 vertex_set ( 0 0 3 ) )
						primitives ( 2 prim_state_idx ( 0 )
							indexed_trilist ( vertex_idxs ( 3 0 1 2 ) normal_idxs ( 1 0 3 ) flags ( 1 00000000 ) ) ) ) )
				)
				distance_level (
					distance_level_header ( dlevel_selection ( 1100 ) hierarchy ( 1 -1 ) )
					sub_objects ( 1 sub_object (
						sub_object_header ( 00000400 -1 -1 000001d2 000001c4
							geometry_info ( 1 1 0 3 0 0 1 0 0 0
								geometry_nodes ( 1 geometry_node ( 1 0 0 0 0 cullable_prims ( 1 1 3 ) ) )
								geometry_node_map ( 1 0 ) )
							subobject_shaders ( 1 0 ) subobject_light_cfgs ( 1 0 ) 0 )
						vertices ( 3
							vertex ( 00000000 0 0 ffffffff ff000000 vertex_uvs ( 1 0 ) )
							vertex ( 00000000 1 0 ffffffff ff000000 vertex_uvs ( 1 0 ) )
							vertex ( 00000000 2 0 ffffffff ff000000 vertex_uvs ( 1 0 ) ) )
						vertex_sets ( 1 vertex_set ( 0 0 3 ) )
						primitives ( 2 prim_state_idx ( 0 )
							indexed_trilist ( vertex_idxs ( 3 0 1 2 ) normal_idxs ( 1 0 3 ) flags ( 1 00000000 ) ) ) ) )
				)
			)
		)
	)
)
)";

// A text shape's distance levels keep their distances.
void level_checks() {
    using namespace openrts::formats;
    const auto bytes = utf16_file(two_level_shape);
    const auto body = load_binary_shape_body(std::string_view(bytes));
    check(body.ok(), "a two-level text shape transcodes");
    if (!body.ok()) return;
    const auto model = parse_binary_shape_model(*body.body);
    check(model.ok(), "and parses");
    check(model.level_distances.size() == 2 && near(model.level_distances[0], 600.0) && near(model.level_distances[1], 1100.0),
          "its levels' distances, 600 and 1100 m (not 0: the coarsest level drawn near)");
}

} // namespace

// The inspector's override (formats/shape_override.hpp): written and read
// back; applied, a primitive state gets a vertex state of its own, the one
// sharing the old keeps it; a shape whose image changed is left alone.
void override_checks() {
    using namespace openrts::formats;
    ShapeOverride data;
    data.set_light_material(1, "TEXTURES/Platform.ACE", -5);
    data.set_light_material(0, "sign.ace", -5);
    data.set_light_material(0, "sign.ace", std::nullopt); // taken back
    check(data.prim_states.size() == 1 && data.prim_states[0].index == 1 && data.prim_states[0].image == "platform.ace",
          "an override keeps the changed state, its image's name in lower case");
    const auto again = parse_shape_override(write_shape_override(data));
    check(again.prim_states.size() == 1 && again.prim_states[0].index == 1 && again.prim_states[0].image == "platform.ace"
              && again.prim_states[0].light_material == -5,
          "an override written and read back");
    ShapeOverride dark;
    check(dark.empty(), "an override without changes is empty");
    dark.night_textures = false;
    const auto dark_again = parse_shape_override(write_shape_override(dark));
    check(!dark.empty() && dark_again.night_textures == false && dark_again.prim_states.empty(),
          "NightTextures ( 0 ) written and read back");
    // The lamps' editor: a shape's lamps in place of its .sd's.
    ShapeOverride lit;
    ShapeLight lamp;
    lamp.position = {1.5f, 7.25f, -2.0f};
    lamp.points_to = {1.5f, 0.0f, 3.0f};
    lamp.radius = {9.0f, 6.5f};
    lamp.colour = 0x80FFE0B0u;
    lamp.flags = "light_cone night_auto positional";
    lamp.distance = 400.0f;
    lamp.attenuation = {2.0f, 0.3f, 0.9f};
    lamp.spot_exponent = 0.25f;
    lamp.source_radius = 0.1f;
    lamp.light_fade = 1.5f;
    lamp.array_count = 4;
    lamp.array_step = {0.0f, 0.0f, 12.0f};
    lamp.lumens = 15000.0f;
    lamp.kelvin = 2000.0f;
    lamp.name = "Фонарь Северный";
    lamp.shadow_priority = 5;
    lit.lights = std::vector<ShapeLight>{lamp, ShapeLight{.position = {0.0f, 3.0f, 0.0f}, .flags = "light_sphere running"}};
    const auto lit_again = parse_shape_override(write_shape_override(lit));
    const bool same_lamp = lit_again.lights && lit_again.lights->size() == 2 && (*lit_again.lights)[0].position == lamp.position
                        && (*lit_again.lights)[0].points_to == lamp.points_to && (*lit_again.lights)[0].radius == lamp.radius
                        && (*lit_again.lights)[0].colour == lamp.colour && (*lit_again.lights)[0].flags == lamp.flags
                        && (*lit_again.lights)[0].distance == lamp.distance && (*lit_again.lights)[0].attenuation == lamp.attenuation
                        && (*lit_again.lights)[0].spot_exponent == lamp.spot_exponent && (*lit_again.lights)[0].light_fade == lamp.light_fade
                        && (*lit_again.lights)[0].array_count == 4 && (*lit_again.lights)[0].array_step == lamp.array_step
                        && (*lit_again.lights)[0].lumens == 15000.0f && (*lit_again.lights)[0].kelvin == 2000.0f
                        && (*lit_again.lights)[0].candela == 0.0f && (*lit_again.lights)[0].name == "Фонарь Северный" && (*lit_again.lights)[1].flags == "light_sphere running"
                        && (*lit_again.lights)[0].shadow_priority == 5 && (*lit_again.lights)[1].shadow_priority == 1;
    check(!lit.empty() && same_lamp, "an override's lamps written and read back");
    ShapeOverride none_lit;
    none_lit.lights = std::vector<ShapeLight>{};
    const auto none_again = parse_shape_override(write_shape_override(none_lit));
    check(none_again.lights && none_again.lights->empty(), "an override with no lamps keeps the shape dark");

    ShapeModel model;
    model.images = {"sign.ace", "platform.ace"};
    model.textures = {{.image_index = 0}, {.image_index = 1}};
    model.vertex_states = {{.light_material_index = -8}};
    model.primitive_states = {{.texture_index = 0, .texture_count = 1, .vertex_state_index = 0},
                              {.texture_index = 1, .texture_count = 1, .vertex_state_index = 0}};
    const auto before = apply_shape_override(model, data);
    check(before.size() == 2 && before[0] == -8 && before[1] == -8, "the light materials before the override");
    check(model.vertex_states.size() == 2 && model.primitive_states[1].vertex_state_index == 1
              && model.vertex_states[1].light_material_index == -5 && model.primitive_states[0].vertex_state_index == 0
              && model.vertex_states[0].light_material_index == -8,
          "the overridden state lit as ordinary, the other still FullBright");

    ShapeModel changed;
    changed.images = {"sign.ace", "other.ace"};
    changed.textures = {{.image_index = 0}, {.image_index = 1}};
    changed.vertex_states = {{.light_material_index = -8}};
    changed.primitive_states = {{.texture_index = 0, .texture_count = 1, .vertex_state_index = 0},
                                {.texture_index = 1, .texture_count = 1, .vertex_state_index = 0}};
    apply_shape_override(changed, data);
    check(changed.vertex_states.size() == 1 && changed.primitive_states[1].vertex_state_index == 0,
          "an override whose image no longer matches is skipped");
}

// LightArray ( n dx dy dz ) of an ESD_LightSources lamp: the Novokuznetsk
// platform's platf_fonar_9.sd has two rows, 4 and 5 lamps 50.118 m apart.
void light_array_checks() {
    using namespace openrts::formats;
    const auto result = parse_shape_description(
        "SIMISA@@@@@@@@@@JINX0t1t______\nShape ( platf_fonar_9.s\n ESD_LightSources ( 2\n"
        "  LightSource ( Position ( -75.323 7.339 -0.903 ) PointsTo ( -75.323 -1.428 -3.207 ) Radius ( 20 20 )\n"
        "   Flags ( NIGHT_AUTO LIGHT_CONE ) LightArray ( 4 50.118 0.0 0.0 ) )\n"
        "  LightSource ( Position ( -100.238 7.339 0.89 ) PointsTo ( -100.238 -1.428 3.207 ) Radius ( 20 20 ) ) ) )");
    check(result.ok() && result.value->lights.size() == 2, "two light sources");
    if (!result.ok() || result.value->lights.size() != 2) return;
    const auto& row = result.value->lights[0];
    check(row.array_count == 4 && std::abs(row.array_step[0] - 50.118f) < 1e-4f && row.array_step[1] == 0.0f,
          "LightArray: four lamps 50.118 m apart along x");
    check(result.value->lights[1].array_count == 0, "a lamp without LightArray is one lamp");
}

// A wheel set's tread (shape_wheels, rail_radius): a 14-gon with its corners
// 12.9° either side of the vertical, so its lowest point hangs 2.5 % short
// of its radius (the 2ТЭ10Ут's 0.512 m against 0.525), rings for the
// flange (0.58 m, inside), the tread's cone (0.540 .. 0.525 m) and the
// axle's end (0.12 m, outside), both sides; a square plane with a wheel's
// picture on it; and a circle drawn 2 cm above its axle (the ЧС7's rear
// wheels: 0.605 m below the axle, 0.645 above, rolling about 0.625).
void wheel_checks() {
    using namespace openrts::formats;
    ShapeModel model;
    const auto node = [&](const char* name, const float y, const float z) {
        ShapeMatrix m;
        m.name = name;
        const float values[12]{1, 0, 0, 0, 1, 0, 0, 0, 1, 0, y, z};
        std::copy(std::begin(values), std::end(values), std::begin(m.values));
        model.matrices.push_back(m);
        model.hierarchy.push_back(-1);
    };
    node("MAIN", 0.0f, 0.0f);
    node("WHEELS11", 0.6f, 3.0f);
    node("Wheels12", 0.6f, -3.0f);
    node("WHEELS13", 0.7f, -6.0f);
    const auto draw = [&](const std::int32_t matrix, const std::vector<std::array<float, 3>>& points) {
        ShapeDrawRange range;
        range.first_index = static_cast<std::uint32_t>(model.indices.size());
        range.matrix_index = matrix;
        for (std::size_t i = 0; i + 2 < points.size(); i += 3) {
            for (std::size_t k = 0; k < 3; ++k) {
                ShapeMeshVertex v;
                std::copy(points[i + k].begin(), points[i + k].end(), v.position);
                model.indices.push_back(static_cast<std::uint32_t>(model.vertices.size()));
                model.vertices.push_back(v);
            }
        }
        range.index_count = static_cast<std::uint32_t>(model.indices.size()) - range.first_index;
        model.draws.push_back(range);
    };
    // Rings as triangle fans from the axle (their corners all that counts).
    std::vector<std::array<float, 3>> wheel;
    const auto ring = [&](const float x, const float radius, const float above = 0.0f) {
        constexpr float pi = 3.14159265f;
        for (int side = -1; side <= 1; side += 2) {
            for (int i = 0; i < 14; ++i) {
                const float a = pi / 14.0f + 2.0f * pi * static_cast<float>(i) / 14.0f;
                const float b = a + 2.0f * pi / 14.0f;
                wheel.push_back({side * x, above, 0.0f});
                wheel.push_back({side * x, above - radius * std::cos(a), radius * std::sin(a)});
                wheel.push_back({side * x, above - radius * std::cos(b), radius * std::sin(b)});
            }
        }
    };
    ring(0.70f, 0.58f);  // the flange
    ring(0.743f, 0.540f);
    ring(0.865f, 0.525f); // the tread's outer edge
    ring(1.05f, 0.12f);   // the axle's end
    draw(1, wheel);
    draw(2, {{0.8f, -0.5f, -0.5f}, {0.8f, 0.5f, -0.5f}, {0.8f, 0.5f, 0.5f}, {0.8f, -0.5f, -0.5f}, {0.8f, 0.5f, 0.5f},
             {0.8f, -0.5f, 0.5f}});
    wheel.clear();
    ring(0.8f, 0.625f, 0.02f);
    draw(3, wheel);
    const auto wheels = shape_wheels(model);
    check(wheels.size() == 4 && !wheels[0].drawn(), "a wheel per node; MAIN's none");
    if (wheels.size() != 4) return;
    check(wheels[1].drawn() && near(wheels[1].axle, 0.6) && near(wheels[1].low, 0.6 - 0.58 * std::cos(3.14159265 / 14.0), 1e-3),
          "the wheel's axle and lowest point in the shape");
    check(near(wheels[1].tread, 0.525, 1e-3), "the tread: the outermost ring's radius, not the flange, the end or the depth");
    check(near(wheels[3].tread, 0.625, 2e-3), "a circle off its axle: the mean of its four sides");
    check(wheels[2].drawn() && wheels[2].tread == 0.0f && near(wheels[2].high - wheels[2].low, 1.0),
          "a plane with a wheel's picture has no tread");
    const auto taken = rail_radius(wheels[1], 0.625f);
    check(taken.drawn && near(taken.radius, 0.525, 1e-3), "WheelRadius 10 cm off the tread: the tread");
    const auto kept = rail_radius(wheels[1], 0.535f);
    check(!kept.drawn && near(kept.radius, 0.535), "within the margin: WheelRadius");
    const auto sunk = rail_radius(wheels[1], 0.505f);
    check(sunk.drawn && near(sunk.radius, 0.525, 1e-3), "a WheelRadius 2 cm short of the tread: the tread");
    check(rail_radius(wheels[1], 0.0f).drawn, "no WheelRadius: the tread");
    const auto plane = rail_radius(wheels[2], 0.625f);
    check(plane.drawn && near(plane.radius, 0.5), "a plane: its half height when WheelRadius is over 5 cm larger");
    check(!rail_radius(wheels[2], 0.52f).drawn, "a plane: WheelRadius within 5 cm kept");
    check(!rail_radius(wheels[0], 0.5f).drawn, "no wheel: WheelRadius");
}

int main() {
    override_checks();
    light_array_checks();
    level_checks();
    wheel_checks();
    using namespace openrts::formats;
    const auto bytes = utf16_file(quad_shape);
    const std::string_view file = bytes;
    check(probe_shape_file(file).representation == ShapeRepresentation::text, "probe sees a text shape");

    const auto body = load_binary_shape_body(file);
    check(body.ok(), "text shape transcodes");
    if (!body.ok()) {
        std::cerr << body.error << '\n';
        return 1;
    }
    const auto model = parse_binary_shape_model(*body.body);
    check(model.ok(), "transcoded shape parses");
    if (!model.ok()) {
        std::cerr << model.error << '\n';
        return 1;
    }
    check(model.vertices.size() == 7 && model.indices.size() == 9, "all vertices and triangles");
    check(model.draws.size() == 2, "one draw per primitive state");
    check(model.images.size() == 1 && model.images[0] == "brick wall.ace", "quoted image name with a space");
    check(model.shader_names.size() == 1 && model.shader_names[0] == "TexDiff", "shader name");
    check(model.textures.size() == 1 && near(model.textures[0].mipmap_lod_bias, -3.0), "texture lod bias is a float");
    check(model.vertex_states.size() == 2 && model.vertex_states[1].matrix_index == 1
              && model.vertex_states[0].light_material_index == -5,
          "vertex states, negative light material");
    check(model.primitive_states.size() == 2 && model.primitive_states[1].vertex_state_index == 1,
          "primitive state after the tex_idxs block");
    check(near(model.vertices[2].uv[0], 1.0) && near(model.vertices[2].uv[1], 1.0), "textured vertex UV");
    check(near(model.vertices[4].position[1], 2.0) && near(model.vertices[4].uv[0], 0.0),
          "vertex without UVs gets (0, 0)");
    check(model.matrices.size() == 2 && model.matrices[1].name == "DOOR_A" && near(model.matrices[1].values[9], 0.5),
          "labelled matrices");
    check(model.hierarchy.size() == 2 && model.hierarchy[1] == 0, "hierarchy");
    check(model.matrices.size() == 2 && model.matrices[0].name == "MAIN" && near(model.matrices[0].values[10], 0.0)
              && near(model.matrices[0].values[0], 1.0) && near(model.matrices[0].values[4], 1.0),
          "matrix 0 is the identity, as RTS never applies it (its 13.5 m lift dropped)");
    check(model.animations.size() == 1 && model.animations[0].frame_count == 2, "animation");
    if (!model.animations.empty()) {
        const auto& nodes = model.animations[0].nodes;
        // Nodes without keys (MAIN) are not kept.
        const auto door = nodes.size() == 1 && nodes[0].name == "DOOR_A" ? &nodes[0] : nullptr;
        check(door && door->matrix_index == 1 && door->rotations.size() == 2 && door->positions.size() == 2,
              "animated node bound by name, tcb and slerp keys");
        if (door && door->rotations.size() == 2) check(near(door->rotations[1].value[1], 0.7071068), "slerp key");
    }

    // Plain 8-bit text works too.
    check(load_binary_shape_body(std::string_view(quad_shape)).ok(), "8-bit text shape");
    const auto truncated = utf16_file("SIMISA@@@@@@@@@@JINX0s1t______\nshape ( points ( 1");
    check(!load_binary_shape_body(std::string_view(truncated)).ok(),
          "truncated text is an error");

    // A cab .sd's ESD_Extended_Animation (the ChS7's controller): Shortcut
    // ( n frames ) sets, sorted as RTS keeps them (0x4BB7BC).
    {
        const auto cab = parse_cab_description(utf16_file(
            "SIMISA@@@@@@@@@@JINX0t1t______\nShape ( cab.s\n ESD_Extended_Animation ( AnimationNode ( Name ( \"C_MAIN\" )\n"
            " Shortcut ( 2 2 12 ) Shortcut ( 2 10 4 ) Shortcut ( 0 ) ) )\n"
            " ESD_Interior ( Switches ( 1 Switch ( ID ( 0 ) Name ( C_MAIN ) States ( 15 12 ) Flags ( CONTROLLERX ) ) ) ) )"));
        check(cab.ok() && cab.switches.size() == 1, "cab with an extended animation parses");
        check(cab.animation_nodes.size() == 1 && cab.animation_nodes[0].name == "C_MAIN", "AnimationNode by name");
        if (cab.animation_nodes.size() == 1) {
            const auto& sets = cab.animation_nodes[0].shortcuts;
            check(sets.size() == 2, "two Shortcut sets, the empty one skipped");
            check(sets.size() == 2 && sets[0] == std::vector<std::uint16_t>{2, 12} && sets[1] == std::vector<std::uint16_t>{4, 10},
                  "Shortcut frames sorted");
        }
    }

    // A block closed with `}` for `)` (VL80T's CabTEPT.sd Animations): RTS
    // counts only ( and ), and finds InteriorGeometryInfo inside the block
    // left open, at any depth; so does openRTS (its chairs).
    {
        const auto cab = parse_cab_description(utf16_file(
            "SIMISA@@@@@@@@@@JINX0t1t______\nShape ( cab.s\n ESD_Interior ( Switches ( 1 Switch ( ID ( 0 ) Name ( C_MAIN ) ) )\n"
            " Animations ( 1 AnimNode ( Name ( \"WIPERS\" ) ) }\n"
            " InteriorGeometryInfo ( InteriorChairs ( 1 Chair ( Position ( 0.8 2.6 6.2 ) Pos1 ( 0.8 2.4 6.2 ) ) ) ) ) )"));
        check(cab.ok() && cab.switches.size() == 1, "a cab with a } for a ) parses");
        check(cab.chairs.size() == 1 && cab.chairs[0].seated[2] > 6.0f, "its chair after the } is read");
    }

    // Quotes inside quotes on one line (the 2ТЭ10У's Hint ( "Пожар "СБРОС"
    // - отсутствует " )): one string, as RTS reads it; the switches and the
    // displays after it stay. MSTS's "a" + "b" is not merged.
    {
        const auto cab = parse_cab_description(utf16_file(
            "SIMISA@@@@@@@@@@JINX0t1t______\nShape ( cab.s\n ESD_Interior ( Switches ( 2\n"
            " Switch ( ID ( 0 ) Name ( fire ) Hint ( \"Fire \"RESET\" - none \" ) States ( 2 0 ) )\n"
            " Switch ( ID ( 1 ) Name ( next ) Hint ( \"a\" + \"b\" ) States ( 2 0 ) ) )\n"
            " Displays ( 1 Display ( ID ( 0 ) Name ( lamp ) DisplayType ( LAMP ) ) ) ) )"));
        check(cab.ok() && cab.switches.size() == 2 && cab.displays.size() == 1, "a hint with quotes inside quotes keeps the cab's controls");
        check(cab.switches.size() == 2 && cab.switches[0].hint == "Fire \"RESET\" - none ", "the quoted word stays in the hint");
        check(cab.switches.size() == 2 && cab.switches[1].name == "next", "the next switch reads on");
    }

    // StateHints in brackets but not in quotes (the ВЛ60's 394,
    // "[Торможение ЭПТ]"): one hint per state, the words joined back; a
    // bracket left open keeps the words as they came.
    {
        const auto cab = parse_cab_description(utf16_file(
            "SIMISA@@@@@@@@@@JINX0t1t______\nShape ( cab.s\n ESD_Interior ( Switches ( 2\n"
            " Switch ( ID ( 3 ) Name ( C_394 ) StateHints ( 7 [Charge] [Running] \"[Lap no feed]\" \"[Lap with feed]\""
            " [Service slow rate] [Service] [Emergency] ) States ( 7 6 ) )\n"
            " Switch ( ID ( 4 ) Name ( odd ) StateHints ( 2 [a b ) States ( 2 0 ) ) ) ) )"));
        check(cab.ok() && cab.switches.size() == 2, "a cab with unquoted bracket hints parses");
        const std::vector<std::string> hints{"[Charge]", "[Running]", "[Lap no feed]", "[Lap with feed]", "[Service slow rate]", "[Service]",
                                             "[Emergency]"};
        check(cab.switches.size() == 2 && cab.switches[0].state_hints == hints, "the ВЛ60's 394: seven hints, the words joined back");
        check(cab.switches.size() == 2 && cab.switches[1].state_hints == std::vector<std::string>{"[a", "b"},
              "a bracket left open: the words as they came");
    }

    // CopySubObjects (the ЭП20's second cab, RTS 0x529F00): a screen takes
    // another's objects, all of them with NumObjects 0, or a slice before
    // its own; parents move with the objects.
    {
        const auto cab = parse_cab_description(utf16_file(
            "SIMISA@@@@@@@@@@JINX0t1t______\nShape ( cab.s\n ESD_Interior ( Displays ( 3\n"
            " Display ( ID ( 180 ) DisplayType ( SCREEN ) DisplayScreen ( TopLeft ( 0 1 0 ) TopRight ( 1 1 0 ) BottomRight ( 1 0 0 )\n"
            "  SubObjects ( 3 SubObject ( SubID ( 0 ) Type ( FRAME ) Hint ( a ) ) SubObject ( SubID ( 1 ) Type ( FRAME ) Hint ( b ) )\n"
            "  SubObject ( SubID ( 2 ) Type ( FRAME ) Hint ( c ) ParentSub ( 1 ) ) ) ) )\n"
            " Display ( ID ( 181 ) DisplayType ( SCREEN ) DisplayScreen ( TopLeft ( 0 1 0 ) TopRight ( 1 1 0 ) BottomRight ( 1 0 0 )\n"
            "  CopySubObjects ( ScreenID ( 180 ) NumObjects ( 0 ) ) ) )\n"
            " Display ( ID ( 182 ) DisplayType ( SCREEN ) DisplayScreen ( TopLeft ( 0 1 0 ) TopRight ( 1 1 0 ) BottomRight ( 1 0 0 )\n"
            "  SubObjects ( 1 SubObject ( SubID ( 0 ) Type ( FRAME ) Hint ( own ) ) )\n"
            "  CopySubObjects ( ScreenID ( 180 ) StartFrom ( 1 ) NumObjects ( 2 ) InsertBefore ( 0 ) ) ) ) ) )"));
        check(cab.ok() && cab.displays.size() == 3, "three screens");
        if (cab.displays.size() == 3) {
            const auto& all = cab.displays[1].screen.objects;
            check(all.size() == 3 && all[0].hint == "a" && all[2].hint == "c" && all[2].parent == 1,
                  "CopySubObjects with NumObjects 0 takes every object, parents kept");
            const auto& part = cab.displays[2].screen.objects;
            check(part.size() == 3 && part[0].hint == "b" && part[1].hint == "c" && part[2].hint == "own" && part[1].parent == 0,
                  "a slice inserted before the screen's own, its parent moved with it");
        }
    }

    // SubObjects ( n ) makes n objects, those not given empty (RTS); with
    // SubIDs ascending with gaps (the 3ЭС4К's MPSU, its ЭПТ's taken out)
    // each takes its SubID's place; SubIDs that are not (missing, out of
    // order) leave the file's order, as RTS.
    {
        const auto cab = parse_cab_description(utf16_file(
            "SIMISA@@@@@@@@@@JINX0t1t______\nShape ( cab.s\n ESD_Interior ( Displays ( 3\n"
            " Display ( ID ( 1 ) DisplayType ( SCREEN ) DisplayScreen ( TopLeft ( 0 1 0 ) TopRight ( 1 1 0 ) BottomRight ( 1 0 0 )\n"
            "  SubObjects ( 6 SubObject ( SubID ( 0 ) Type ( FRAME ) Hint ( a ) ) SubObject ( SubID ( 1 ) Type ( FRAME ) Hint ( b ) )\n"
            "  SubObject ( SubID ( 4 ) Type ( FRAME ) Hint ( e ) ) SubObject ( SubID ( 5 ) Type ( FRAME ) Hint ( f ) ParentSub ( 4 ) ) ) ) )\n"
            " Display ( ID ( 2 ) DisplayType ( SCREEN ) DisplayScreen ( TopLeft ( 0 1 0 ) TopRight ( 1 1 0 ) BottomRight ( 1 0 0 )\n"
            "  SubObjects ( 4 SubObject ( Type ( FRAME ) Hint ( a ) ) SubObject ( Type ( FRAME ) Hint ( b ) ) ) ) )\n"
            " Display ( ID ( 3 ) DisplayType ( SCREEN ) DisplayScreen ( TopLeft ( 0 1 0 ) TopRight ( 1 1 0 ) BottomRight ( 1 0 0 )\n"
            "  SubObjects ( 3 SubObject ( SubID ( 2 ) Type ( FRAME ) Hint ( a ) ) SubObject ( SubID ( 0 ) Type ( FRAME ) Hint ( b ) ) ) ) ) ) )"));
        check(cab.ok() && cab.displays.size() == 3, "three screens");
        if (cab.displays.size() == 3) {
            const auto& gaps = cab.displays[0].screen.objects;
            check(gaps.size() == 6 && gaps[0].hint == "a" && gaps[1].hint == "b" && gaps[2].hint.empty() && gaps[3].textures.empty() &&
                      gaps[4].hint == "e" && gaps[5].hint == "f" && gaps[5].parent == 4,
                  "SubIDs with gaps: each at its SubID, the gaps empty");
            const auto& padded = cab.displays[1].screen.objects;
            check(padded.size() == 4 && padded[1].hint == "b" && padded[3].hint.empty(), "no SubIDs: the file's order, made up to SubObjects");
            const auto& order = cab.displays[2].screen.objects;
            check(order.size() == 3 && order[0].hint == "a" && order[1].hint == "b", "SubIDs out of order: the file's order");
        }
    }

    // A screen label's Alphabet with brackets in it (the EP2D's "...()+/Ё"):
    // RTS takes the block's first word, brackets and all (0x4578C0,
    // 0x458688); read as a nested block, the alphabet was lost and the
    // label drew nothing.
    {
        const auto cab = parse_cab_description(utf16_file(
            "SIMISA@@@@@@@@@@JINX0t1t______\nShape ( cab.s\n ESD_Interior ( Displays ( 1 Display ( ID ( 0 ) DisplayType ( SCREEN )\n"
            " DisplayScreen ( TopLeft ( 0 1 0 ) TopRight ( 1 1 0 ) BottomRight ( 1 0 0 ) SubObjects ( 2\n"
            " SubObject ( SubID ( 0 ) Type ( LABEL ) Area ( 0 0 1 1 ) UV ( 0 0 1 1 ) Textures ( 1 \"f.ace\" )\n"
            "  CharacterWidth ( 0.1 0.1 ) CharacterHeight ( 0.1 0.1 ) Alphabet ( 01.AB-()+/Z ) MaxStringLength ( 4 ) )\n"
            " SubObject ( SubID ( 1 ) Type ( LABEL ) Area ( 0 0 1 1 ) UV ( 0 0 1 1 ) Textures ( 1 \"f.ace\" )\n"
            "  CharacterWidth ( 0.1 0.1 ) CharacterHeight ( 0.1 0.1 ) Alphabet ( \"0 1\" ) MaxStringLength ( 2 ) ) ) ) ) ) ) )"));
        check(cab.ok() && cab.displays.size() == 1 && cab.displays[0].screen.objects.size() == 2, "a screen with two labels");
        if (cab.displays.size() == 1 && cab.displays[0].screen.objects.size() == 2) {
            const auto& labels = cab.displays[0].screen.objects;
            check(labels[0].alphabet == U"01.AB-()+/Z", "an Alphabet with brackets: one word, brackets and all");
            check(labels[0].max_length == 4, "the keys after it still read");
            check(labels[1].alphabet == U"0 1", "a quoted Alphabet keeps its space");
        }
    }

    // A car's WagonObjects (the VL60's .sd): the wheel chocks shown by their
    // state, the end cocks by key frames.
    {
        const auto details = parse_exterior_details(utf16_file(
            "SIMISA@@@@@@@@@@JINX0t1t______\nShape ( vl60.s\n ESD_Exterior_Details ( WagonObjects (\n"
            " DragB ( ChildNodes ( 1 BASH1 ) FirstStateInvisible ( 1 ) NumStates ( 2 ) AnimTime ( 0.001 ) )\n"
            " DragA ( ChildNodes ( 1 BASH2 ) FirstStateInvisible ( 1 ) NumStates ( 2 ) )\n"
            " EndValveA ( ChildNodes ( 2 KR_PMA KR_TMA ) NumStates ( 2 ) StateKeyFrames ( 1 0 ) ) ) ) )"));
        check(details.wagon_objects.size() == 3, "three wagon objects");
        if (details.wagon_objects.size() == 3) {
            const auto& b = details.wagon_objects[0];
            check(b.kind == "dragb" && b.nodes == std::vector<std::string>{"BASH1"} && b.first_state_invisible && b.num_states == 2,
                  "DragB: its node, hidden in state 0");
            const auto& valve = details.wagon_objects[2];
            check(valve.kind == "endvalvea" && valve.nodes.size() == 2 && !valve.first_state_invisible && valve.state_key_frames.size() == 1,
                  "EndValveA: two nodes, a key frame");
        }
    }

    // A block left open (the 2TE116's InteriorDoors, a ')' missing): the
    // windows and chairs after it are still found.
    {
        const auto cab = parse_cab_description(utf16_file(
            "SIMISA@@@@@@@@@@JINX0t1t______\nShape ( cab.s\n ESD_Interior ( Switches ( 1 Switch ( ID ( 0 ) Name ( C_MAIN ) ) )\n"
            " InteriorGeometryInfo ( InteriorDoors ( 1 InteriorDoor ( Name ( D1 ) Connects ( CABIN EXTERIOR ) )\n"
            " InteriorWindows ( 1 InteriorWindow ( Name ( W1 ) CanBeOpened ( 1 ) ) )\n"
            " InteriorChairs ( 1 Chair ( Position ( 0.7 2.5 9.6 ) Pos1 ( 0.7 2.4 9.8 ) ) ) ) ) )"));
        check(cab.doors.size() == 1, "the open block's door");
        check(cab.windows.size() == 1 && cab.chairs.size() == 1 && cab.chairs[0].seated[2] > 9.0f,
              "the window and the chair inside the open block");
    }

    // SMSTriggers of a door and a window (the VL80T's DOOR_A: 48 49): the
    // codes for the car's sounds as it opens and shuts.
    {
        const auto cab = parse_cab_description(utf16_file(
            "SIMISA@@@@@@@@@@JINX0t1t______\nShape ( cab.s\n ESD_Interior ( Switches ( 1 Switch ( ID ( 0 ) Name ( C_MAIN ) ) )\n"
            " InteriorGeometryInfo ( InteriorDoors ( 2 InteriorDoor ( Name ( DOOR_A ) Connects ( MACHINE EXTERIOR ) SMSTriggers ( 48 49 ) )\n"
            " InteriorDoor ( Name ( DOOR_A1 ) ParentObject ( 0 ) ) )\n"
            " InteriorWindows ( 1 InteriorWindow ( Name ( W1 ) CanBeOpened ( 1 ) SMSTriggers ( 200 201 ) ) ) ) ) )"));
        check(cab.doors.size() == 2 && cab.doors[0].sms_triggers[0] == 48 && cab.doors[0].sms_triggers[1] == 49
                  && cab.doors[1].sms_triggers[0] == 0,
              "a door's SMSTriggers, none on its child");
        check(cab.doors.size() == 2 && cab.doors[0].parent == -1 && cab.doors[1].parent == 0,
              "a door following another (ParentObject)");
        check(cab.windows.size() == 1 && cab.windows[0].sms_triggers[0] == 200 && cab.windows[0].sms_triggers[1] == 201,
              "a window's SMSTriggers");
    }

    // ParentObject: the EP1M's blind pieces follow shtora8_1 (and through it
    // a root further up).
    {
        const auto cab = parse_cab_description(utf16_file(
            "SIMISA@@@@@@@@@@JINX0t1t______\nShape ( cab.s\n ESD_Interior ( Switches ( 4\n"
            " Switch ( ID ( 600 ) Name ( shtora_root ) )\n"
            " Switch ( ID ( 601 ) Name ( shtora8_1 ) ParentObject ( 600 ) States ( 100 0 ) )\n"
            " Switch ( ID ( 630 ) Name ( shtora8_2 ) ParentObject ( 601 ) States ( 100 0 ) )\n"
            " Switch ( ID ( 5 ) Name ( other ) ) ) ) )"));
        const auto* piece = cab.find_switch(630);
        check(piece && piece->parent == 601, "ParentObject read");
        check(cab.root_switch(630) == 600 && cab.root_switch(601) == 600 && cab.root_switch(5) == 5, "the root through the chain");
    }

    if (failures == 0) std::cout << "shape text: all checks passed\n";
    return failures == 0 ? 0 : 1;
}
