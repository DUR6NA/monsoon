// OpenGL 3.3 core / OpenGL ES 3.0 shaders. compile.py splits this file at the
// "//@ <name>" markers and emits generated/shaders_glsl.h; each stage is
// assembled at runtime as: #version line + precision + prelude + common.h + stage.

//@ prelude
#define saturate(x) clamp((x), 0.0, 1.0)
uniform sampler2D u_tex;
uniform vec4 u_viewport;
vec4 tex_sample(vec2 uv) { return textureLod(u_tex, uv, 0.0); }
vec2 tex_size() { return vec2(textureSize(u_tex, 0)); }

//@ quad_vs
layout(location = 0) in vec4 a_rect;
layout(location = 1) in vec4 a_radii;
layout(location = 2) in vec4 a_geom;
layout(location = 3) in vec4 a_c0;
layout(location = 4) in vec4 a_c1;
layout(location = 5) in vec4 a_c2;
layout(location = 6) in vec4 a_c3;
layout(location = 7) in vec4 a_stops;
layout(location = 8) in vec4 a_bcol;
layout(location = 9) in vec2 a_params;
layout(location = 10) in uvec4 a_clip;
layout(location = 11) in uint a_flags;

out vec2 v_pos;
out vec2 v_local;
flat out vec4 v_rect;
flat out vec4 v_radii;
flat out vec4 v_geom;
flat out vec4 v_c0;
flat out vec4 v_c1;
flat out vec4 v_c2;
flat out vec4 v_c3;
flat out vec4 v_stops;
flat out vec4 v_bcol;
flat out vec4 v_clip;
flat out vec2 v_params;
flat out uint v_flags;

void main() {
    vec4 clip = vec4(a_clip);
    vec2 pos;
    vec2 local;
    quad_geometry(uint(gl_VertexID), a_rect, a_geom, a_params.x, clip, a_flags, pos, local);
    gl_Position = to_clip(pos, u_viewport.xy);
    v_pos = pos;
    v_local = local;
    v_rect = a_rect;
    v_radii = a_radii;
    v_geom = a_geom;
    v_c0 = premul(a_c0);
    v_c1 = premul(a_c1);
    v_c2 = premul(a_c2);
    v_c3 = premul(a_c3);
    v_stops = a_stops;
    v_bcol = premul(a_bcol);
    v_clip = clip;
    v_params = a_params;
    v_flags = a_flags;
}

//@ quad_fs
in vec2 v_pos;
in vec2 v_local;
flat in vec4 v_rect;
flat in vec4 v_radii;
flat in vec4 v_geom;
flat in vec4 v_c0;
flat in vec4 v_c1;
flat in vec4 v_c2;
flat in vec4 v_c3;
flat in vec4 v_stops;
flat in vec4 v_bcol;
flat in vec4 v_clip;
flat in vec2 v_params;
flat in uint v_flags;
layout(location = 0) out vec4 o_color;

void main() {
    o_color = quad_fragment(v_pos, v_local, v_rect, v_radii, v_geom, v_c0, v_c1, v_c2, v_c3,
                            v_stops, v_bcol, v_params, v_clip, v_flags);
}

//@ mesh_vs
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec4 a_edge;
layout(location = 2) in vec4 a_geom;
layout(location = 3) in vec4 a_c0;
layout(location = 4) in vec4 a_c1;
layout(location = 5) in vec4 a_c2;
layout(location = 6) in vec4 a_c3;
layout(location = 7) in vec4 a_stops;
layout(location = 8) in uvec4 a_clip;
layout(location = 9) in float a_clip_radius;
layout(location = 10) in uint a_flags;

out vec2 v_pos;
out vec4 v_edge;
flat out vec4 v_geom;
flat out vec4 v_c0;
flat out vec4 v_c1;
flat out vec4 v_c2;
flat out vec4 v_c3;
flat out vec4 v_stops;
flat out vec4 v_clip;
flat out float v_clip_radius;
flat out uint v_flags;

void main() {
    gl_Position = to_clip(a_pos, u_viewport.xy);
    v_pos = a_pos;
    v_edge = a_edge;
    v_geom = a_geom;
    v_c0 = premul(a_c0);
    v_c1 = premul(a_c1);
    v_c2 = premul(a_c2);
    v_c3 = premul(a_c3);
    v_stops = a_stops;
    v_clip = vec4(a_clip);
    v_clip_radius = a_clip_radius;
    v_flags = a_flags;
}

//@ mesh_fs
in vec2 v_pos;
in vec4 v_edge;
flat in vec4 v_geom;
flat in vec4 v_c0;
flat in vec4 v_c1;
flat in vec4 v_c2;
flat in vec4 v_c3;
flat in vec4 v_stops;
flat in vec4 v_clip;
flat in float v_clip_radius;
flat in uint v_flags;
layout(location = 0) out vec4 o_color;

void main() {
    o_color = mesh_fragment(v_pos, v_edge, v_geom, v_c0, v_c1, v_c2, v_c3, v_stops, v_clip,
                            v_clip_radius, v_flags);
}
