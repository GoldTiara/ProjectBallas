// SPDX-License-Identifier: GPL-3.0-or-later
#version 450

layout(set = 0, binding = 0) uniform sampler2D tex;
layout(set = 2, binding = 0) uniform sampler2D env;  // a MatFX environment map

layout(push_constant) uniform Params {
  mat4 mvp;
  vec4 material;
  vec4 flags;
  vec4 depth;  // z: environment map coefficient
  vec4 fog;
} p;

// With the GS depth output on, a second target gets the depth the PS2 would
// have drawn each fragment with, for merging into the PS2 renderer's frame.
layout(constant_id = 0) const bool kGsDepth = false;

layout(location = 0) in vec2 in_uv;
layout(location = 1) in vec4 in_colour;
layout(location = 2) in vec3 in_view_normal;
layout(location = 3) in vec4 in_fog;
layout(location = 0) out vec4 out_colour;
layout(location = 1) out uint out_gs_depth;

void main() {
  vec4 c = in_colour;
  if (p.flags.y > 0.5) c *= texture(tex, in_uv);
  // Alpha test: keep alpha >= z when z > 0 (cut-out meshes), alpha < -z
  // when z < 0 (their fringe, drawn afterwards without depth writes).
  if (p.flags.z > 0.0 ? c.a < p.flags.z : (p.flags.z < 0.0 && c.a >= -p.flags.z)) discard;
  if (p.depth.z > 0.0) {
    // RenderWare's environment map: a sphere map looked up with the
    // normal in camera space, added in proportion to the coefficient.
    const float n = length(in_view_normal);
    const vec2 uv = n > 0.0 ? in_view_normal.xy / n * vec2(0.5, -0.5) + 0.5 : vec2(0.5);
    c.rgb = min(c.rgb + texture(env, uv).rgb * p.depth.z, vec3(1.0));
  }
  c.rgb = mix(in_fog.rgb, c.rgb, in_fog.a);
  out_colour = c;  // alpha matters to the translucent pipelines only
  // gl_FragCoord.w is 1 / the view distance.
  if (kGsDepth) out_gs_depth = uint(clamp(p.depth.x * gl_FragCoord.w + p.depth.y, 1.0, 4294967040.0));
}
