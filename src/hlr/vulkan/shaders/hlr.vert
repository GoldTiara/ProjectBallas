// SPDX-License-Identifier: GPL-3.0-or-later
// High-level renderer: world geometry decoded from the game's native PS2 data.
#version 450

layout(location = 0) in vec3 in_pos;
layout(location = 1) in vec2 in_uv;
layout(location = 2) in vec4 in_colour;  // day prelight; 0.5 (0x80) is 1.0 on the PS2
layout(location = 3) in vec4 in_night;

layout(push_constant) uniform Params {
  mat4 mvp;
  vec4 material;  // material colour
  vec4 flags;     // x: vertex colours present, y: texture present, z: alpha reference
  vec4 depth;     // x, y: the GS depth of view distance w is x / w + y
} p;

layout(location = 0) out vec2 out_uv;
layout(location = 1) out vec4 out_colour;

void main() {
  gl_Position = p.mvp * vec4(in_pos, 1.0);
  out_uv = in_uv;
  vec4 c = p.flags.x > 0.5 ? min(in_colour * 2.0, vec4(1.0)) : vec4(1.0);
  out_colour = c * p.material;
}
