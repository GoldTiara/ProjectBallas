// SPDX-License-Identifier: GPL-3.0-or-later
#version 450

layout(set = 0, binding = 0) uniform sampler2D tex;

layout(push_constant) uniform Params {
  mat4 mvp;
  vec4 material;
  vec4 flags;
} p;

layout(location = 0) in vec2 in_uv;
layout(location = 1) in vec4 in_colour;
layout(location = 0) out vec4 out_colour;

void main() {
  vec4 c = in_colour;
  if (p.flags.y > 0.5) c *= texture(tex, in_uv);
  if (c.a < p.flags.z) discard;
  out_colour = vec4(c.rgb, 1.0);
}
