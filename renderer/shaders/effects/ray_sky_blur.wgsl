// The sky and the light thrown back by rays (effects/ray_sky) summed over a
// 5 x 5 box of the pixels on the same surface (as effects/ray_shadow_blur: a
// neighbour's depth where the pixel's plane has it), so its 25 directions a
// block make one value; then beside GTAO's occlusion, in two layers the main
// pass reads (common/effects_main: effects_ao, effects_sky_seen,
// effects_bounce):
//   layer 0: r the occlusion (1 without it), g the sky seen;
//   layer 1: rgb the light thrown back, as the albedo takes it: the rays
//     that met something, by the light of those the last frame saw; the
//     rays down's less the ground's light the main pass's sky light has for
//     them (its probe's ground: the sky seen hides the sky's part of that
//     light alone, effects_sky_seen_facing), over all the rays.

@group(0) @binding(0) var<uniform> effects: Effects;
@group(0) @binding(1) var scene_depth: texture_depth_2d;
@group(0) @binding(2) var sky_raw: texture_2d<f32>;
@group(0) @binding(3) var both: texture_storage_2d_array<rgba16float, write>;
@group(0) @binding(4) var occlusion: texture_2d<f32>;
@group(0) @binding(5) var thrown_up: texture_2d<f32>;
@group(0) @binding(6) var thrown_down: texture_2d<f32>;
@group(0) @binding(7) var sky_cube: texture_cube<f32>;
@group(0) @binding(8) var sky_cube_sampler: sampler;

// The view depth of a pre-pass depth value.
fn view_depth_of(d: f32) -> f32 {
    let v = effects.inv_projection * vec4<f32>(0.0, 0.0, d, 1.0);
    return abs(v.z / v.w);
}

@compute @workgroup_size(8, 8)
fn ray_sky_blur(@builtin(global_invocation_id) id: vec3<u32>) {
    let dims = vec2<i32>(textureDimensions(sky_raw));
    let p = vec2<i32>(id.xy);
    if (p.x >= dims.x || p.y >= dims.y) { return; }
    let centre = view_depth_of(textureLoad(scene_depth, p, 0));
    // The plane's slope: the nearer neighbour's step on each axis; at the
    // frame's edge the side inside it.
    let right = view_depth_of(textureLoad(scene_depth, min(p + vec2<i32>(1, 0), dims - 1), 0)) - centre;
    let left = centre - view_depth_of(textureLoad(scene_depth, max(p - vec2<i32>(1, 0), vec2<i32>(0)), 0));
    let below = view_depth_of(textureLoad(scene_depth, min(p + vec2<i32>(0, 1), dims - 1), 0)) - centre;
    let above = centre - view_depth_of(textureLoad(scene_depth, max(p - vec2<i32>(0, 1), vec2<i32>(0)), 0));
    let last = dims - 1;
    let slope = vec2<f32>(select(left, right, p.x == 0 || (p.x < last.x && abs(right) < abs(left))),
                          select(above, below, p.y == 0 || (p.y < last.y && abs(below) < abs(above))));
    var sky = vec4<f32>(0.0);
    var up = vec4<f32>(0.0);
    var down = vec4<f32>(0.0);
    var pixels = 0.0;
    for (var y = -2; y <= 2; y = y + 1) {
        for (var x = -2; x <= 2; x = x + 1) {
            let q = p + vec2<i32>(x, y);
            // Off the frame: none (the edge's pixel taken again in their
            // place counted its rays three times: one that met a lit screen
            // a bright dot along the frame's edge, testers 2026-12-03).
            if (any(q < vec2<i32>(0)) || any(q >= dims)) { continue; }
            let depth = view_depth_of(textureLoad(scene_depth, q, 0));
            // Within 1% (and 2 cm) of where the plane has it: the same surface.
            let expected = centre + dot(slope, vec2<f32>(f32(q.x - p.x), f32(q.y - p.y)));
            if (abs(depth - expected) > 0.01 * centre + 0.02 && any(q != p)) { continue; }
            sky = sky + textureLoad(sky_raw, q, 0);
            up = up + textureLoad(thrown_up, q, 0);
            down = down + textureLoad(thrown_down, q, 0);
            pixels = pixels + 1.0;
        }
    }
    let seen = select(1.0, sky.x / sky.y, sky.y > 0.0);
    // The rays up that met what the last frame did not see (off the
    // screen, behind something) as bright as those it saw.
    let met_up = select(vec3<f32>(0.0), up.rgb / max(up.a, 1.0) * down.a, up.a > 0.0);
    // The rays down: the light of those the last frame saw stands for the
    // rest, less the ground's (the probe's straight down, as the diffuse
    // part takes it; none without the sky's light).
    var ground = vec3<f32>(0.0);
    if (effects.sky_light.x > 0.5) {
        ground = textureSampleLevel(sky_cube, sky_cube_sampler, vec3<f32>(0.0, -1.0, 0.0), effects.sky_light.y).rgb * effects.sky_tune.x;
    }
    let met_down = select(vec3<f32>(0.0), (down.rgb / max(sky.z, 1.0) - ground) * sky.w, sky.z > 0.0);
    let rays = max(pixels * max(effects.rays.y, 1.0), 1.0);
    let thrown = select(vec3<f32>(0.0), (met_up + met_down) / rays * effects.light.z, effects.light.x > 0.5);
    let ao = select(1.0, textureLoad(occlusion, p, 0).r, effects.flags.y != 0u);
    textureStore(both, p, 0, vec4<f32>(ao, seen, 0.0, 1.0));
    textureStore(both, p, 1, vec4<f32>(thrown, 1.0));
}
