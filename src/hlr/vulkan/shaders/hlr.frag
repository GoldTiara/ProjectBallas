// SPDX-License-Identifier: GPL-3.0-or-later
#version 450

layout(set = 0, binding = 0) uniform sampler2D tex;

layout(push_constant) uniform Params {
  mat4 mvp;
  vec4 material;
  vec4 flags;
  vec4 depth;
} p;

// With the GS depth output on, a second target gets the depth the PS2 would
// have drawn each fragment with, for merging into the PS2 renderer's frame.
layout(constant_id = 0) const bool kGsDepth = false;

layout(location = 0) in vec2 in_uv;
layout(location = 1) in vec4 in_colour;
layout(location = 0) out vec4 out_colour;
layout(location = 1) out uint out_gs_depth;

void main() {
  vec4 c = in_colour;
  if (p.flags.y > 0.5) c *= texture(tex, in_uv);
  if (c.a < p.flags.z) discard;
  out_colour = vec4(c.rgb, 1.0);
  // gl_FragCoord.w is 1 / the view distance.
  if (kGsDepth) out_gs_depth = uint(clamp(p.depth.x * gl_FragCoord.w + p.depth.y, 1.0, 4294967040.0));
}
