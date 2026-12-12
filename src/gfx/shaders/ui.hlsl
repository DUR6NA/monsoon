// SDL_GPU shaders (compiled offline by compile.py to DXIL for Direct3D 12 and
// SPIR-V for Vulkan). The math lives in common.h and is shared with GLSL.
//
// Resource layout required by SDL_GPU:
//   vertex   uniforms  -> (b0, space1) / SPIR-V set 1
//   fragment texture   -> (t0/s0, space2) / SPIR-V set 2, combined image sampler

#define vec2 float2
#define vec3 float3
#define vec4 float4
#define uvec4 uint4
#define mix lerp
#define fract frac

[[vk::combinedImageSampler]] [[vk::binding(0, 2)]] Texture2D<float4> u_tex : register(t0, space2);
[[vk::combinedImageSampler]] [[vk::binding(0, 2)]] SamplerState u_smp : register(s0, space2);

[[vk::binding(0, 1)]] cbuffer VertexUniforms : register(b0, space1) {
    float4 u_viewport;  // xy = render target size in pixels
};

float4 tex_sample(float2 uv) { return u_tex.SampleLevel(u_smp, uv, 0.0); }
float2 tex_size() {
    uint w, h;
    u_tex.GetDimensions(w, h);
    return float2(float(w), float(h));
}

#include "common.h"

// ---------------------------------------------------------------------------
// Instanced quads

struct QuadIn {
    [[vk::location(0)]] float4 rect : TEXCOORD0;
    [[vk::location(1)]] float4 radii : TEXCOORD1;
    [[vk::location(2)]] float4 geom : TEXCOORD2;
    [[vk::location(3)]] float4 c0 : TEXCOORD3;
    [[vk::location(4)]] float4 c1 : TEXCOORD4;
    [[vk::location(5)]] float4 c2 : TEXCOORD5;
    [[vk::location(6)]] float4 c3 : TEXCOORD6;
    [[vk::location(7)]] float4 stops : TEXCOORD7;
    [[vk::location(8)]] float4 bcol : TEXCOORD8;
    [[vk::location(9)]] float2 params : TEXCOORD9;
    [[vk::location(10)]] uint4 clip : TEXCOORD10;
    [[vk::location(11)]] uint flags : TEXCOORD11;
    uint vid : SV_VertexID;
};

struct QuadV2F {
    float4 position : SV_Position;
    [[vk::location(0)]] float2 pos : TEXCOORD0;
    [[vk::location(1)]] float2 local : TEXCOORD1;
    [[vk::location(2)]] nointerpolation float4 rect : TEXCOORD2;
    [[vk::location(3)]] nointerpolation float4 radii : TEXCOORD3;
    [[vk::location(4)]] nointerpolation float4 geom : TEXCOORD4;
    [[vk::location(5)]] nointerpolation float4 c0 : TEXCOORD5;
    [[vk::location(6)]] nointerpolation float4 c1 : TEXCOORD6;
    [[vk::location(7)]] nointerpolation float4 c2 : TEXCOORD7;
    [[vk::location(8)]] nointerpolation float4 c3 : TEXCOORD8;
    [[vk::location(9)]] nointerpolation float4 stops : TEXCOORD9;
    [[vk::location(10)]] nointerpolation float4 bcol : TEXCOORD10;
    [[vk::location(11)]] nointerpolation float4 clip : TEXCOORD11;
    [[vk::location(12)]] nointerpolation float2 params : TEXCOORD12;
    [[vk::location(13)]] nointerpolation uint flags : TEXCOORD13;
};

QuadV2F vs_quad(QuadIn i) {
    QuadV2F o;
    float4 clip = float4(i.clip);
    float2 pos;
    float2 local;
    quad_geometry(i.vid, i.rect, i.geom, i.params.x, clip, i.flags, pos, local);
    o.position = to_clip(pos, u_viewport.xy);
    o.pos = pos;
    o.local = local;
    o.rect = i.rect;
    o.radii = i.radii;
    o.geom = i.geom;
    o.c0 = premul(i.c0);
    o.c1 = premul(i.c1);
    o.c2 = premul(i.c2);
    o.c3 = premul(i.c3);
    o.stops = i.stops;
    o.bcol = premul(i.bcol);
    o.clip = clip;
    o.params = i.params;
    o.flags = i.flags;
    return o;
}

float4 ps_quad(QuadV2F v) : SV_Target0 {
    return quad_fragment(v.pos, v.local, v.rect, v.radii, v.geom, v.c0, v.c1, v.c2, v.c3,
                         v.stops, v.bcol, v.params, v.clip, v.flags);
}

// ---------------------------------------------------------------------------
// Triangle meshes

struct MeshIn {
    [[vk::location(0)]] float2 pos : TEXCOORD0;
    [[vk::location(1)]] float4 edge : TEXCOORD1;
    [[vk::location(2)]] float4 geom : TEXCOORD2;
    [[vk::location(3)]] float4 c0 : TEXCOORD3;
    [[vk::location(4)]] float4 c1 : TEXCOORD4;
    [[vk::location(5)]] float4 c2 : TEXCOORD5;
    [[vk::location(6)]] float4 c3 : TEXCOORD6;
    [[vk::location(7)]] float4 stops : TEXCOORD7;
    [[vk::location(8)]] uint4 clip : TEXCOORD8;
    [[vk::location(9)]] float clip_radius : TEXCOORD9;
    [[vk::location(10)]] uint flags : TEXCOORD10;
};

struct MeshV2F {
    float4 position : SV_Position;
    [[vk::location(0)]] float2 pos : TEXCOORD0;
    [[vk::location(1)]] float4 edge : TEXCOORD1;
    [[vk::location(2)]] nointerpolation float4 geom : TEXCOORD2;
    [[vk::location(3)]] nointerpolation float4 c0 : TEXCOORD3;
    [[vk::location(4)]] nointerpolation float4 c1 : TEXCOORD4;
    [[vk::location(5)]] nointerpolation float4 c2 : TEXCOORD5;
    [[vk::location(6)]] nointerpolation float4 c3 : TEXCOORD6;
    [[vk::location(7)]] nointerpolation float4 stops : TEXCOORD7;
    [[vk::location(8)]] nointerpolation float4 clip : TEXCOORD8;
    [[vk::location(9)]] nointerpolation float clip_radius : TEXCOORD9;
    [[vk::location(10)]] nointerpolation uint flags : TEXCOORD10;
};

MeshV2F vs_mesh(MeshIn i) {
    MeshV2F o;
    o.position = to_clip(i.pos, u_viewport.xy);
    o.pos = i.pos;
    o.edge = i.edge;
    o.geom = i.geom;
    o.c0 = premul(i.c0);
    o.c1 = premul(i.c1);
    o.c2 = premul(i.c2);
    o.c3 = premul(i.c3);
    o.stops = i.stops;
    o.clip = float4(i.clip);
    o.clip_radius = i.clip_radius;
    o.flags = i.flags;
    return o;
}

float4 ps_mesh(MeshV2F v) : SV_Target0 {
    return mesh_fragment(v.pos, v.edge, v.geom, v.c0, v.c1, v.c2, v.c3, v.stops, v.clip,
                         v.clip_radius, v.flags);
}
