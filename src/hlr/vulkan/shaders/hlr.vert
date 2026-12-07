// SPDX-License-Identifier: GPL-3.0-or-later
// High-level renderer: world geometry decoded from the game's native PS2 data.
// Compiled a second time with SKINNED for skinned atomics (the game's peds),
// whose vertices are put in place by up to four bones each.
#version 450

layout(location = 0) in vec3 in_pos;
layout(location = 1) in vec2 in_uv;
layout(location = 2) in vec4 in_colour;  // day prelight; 0.5 (0x80) is 1.0 on the PS2
layout(location = 3) in vec4 in_night;
layout(location = 6) in vec3 in_normal;

layout(push_constant) uniform Params {
  mat4 mvp;
  vec4 material;  // material colour
  vec4 flags;     // x: vertex colours present, y: texture present, z: alpha reference, w: the item's data
  vec4 depth;     // x, y: the GS depth of view distance w is x / w + y; z: environment map coefficient;
                  // w: the material's ambient coefficient
} p;

// Every item's data for the frame, from index flags.w: the ambient light
// (w: 0 if the item is unlit, else 1 + its directional light count), the
// rows of the matrix that turns its normals into camera space, each
// directional light's colour and the direction it shines in, in the
// normals' space; then a skinned item's bones, three
// columns each: out.c = dot(vec4(pos, 1), column c), as RenderWare's row
// form. They take a vertex to world space less the atomic's position, which
// mvp adds.
layout(std430, set = 1, binding = 0) readonly buffer Items {
  vec4 data[];
} items;

#ifdef SKINNED
layout(location = 4) in vec4 in_weights;
layout(location = 5) in uvec4 in_bones;

vec3 bone_point(uint b, vec4 v) {
  const uint first = uint(p.flags.w);
  const uint lights = uint(items.data[first].w);
  const uint i = first + 4u + 2u * max(lights, 1u) - 2u + b * 3u;
  return vec3(dot(v, items.data[i]), dot(v, items.data[i + 1u]), dot(v, items.data[i + 2u]));
}
#endif

layout(location = 0) out vec2 out_uv;
layout(location = 1) out vec4 out_colour;
layout(location = 2) out vec3 out_view_normal;  // for environment maps

void main() {
#ifdef SKINNED
  vec3 pos = vec3(0.0), normal = vec3(0.0);
  float total = 0.0;
  for (int k = 0; k < 4; ++k)
    if (in_weights[k] > 0.0) {
      pos += in_weights[k] * bone_point(in_bones[k], vec4(in_pos, 1.0));
      normal += in_weights[k] * bone_point(in_bones[k], vec4(in_normal, 0.0));
      total += in_weights[k];
    }
  if (total > 0.0) pos /= total;  // the stored weights only nearly sum to one
#else
  const vec3 pos = in_pos;
  const vec3 normal = in_normal;
#endif
  gl_Position = p.mvp * vec4(pos, 1.0);
  out_uv = in_uv;
  vec4 c = p.flags.x > 0.5 ? min(in_colour * 2.0, vec4(1.0)) : vec4(1.0);
  const uint item = uint(p.flags.w);
  const vec4 ambient = items.data[item];
  out_view_normal = vec3(dot(normal, items.data[item + 1u].xyz), dot(normal, items.data[item + 2u].xyz),
                         dot(normal, items.data[item + 3u].xyz));
  if (ambient.w > 0.5) {
    // RenderWare's lighting: ambient plus each directional light on the
    // normal, clamped, in place of the prelight.
    const float n = length(normal);
    const vec3 unit = n > 0.0 ? normal / n : vec3(0.0);
    vec3 light = ambient.rgb * p.depth.w;
    const uint count = uint(ambient.w) - 1u;
    for (uint i = 0u; i < count; ++i)
      light += items.data[item + 4u + 2u * i].rgb * max(0.0, -dot(unit, items.data[item + 5u + 2u * i].xyz));
    c.rgb = min(light, vec3(1.0));
  }
  out_colour = c * p.material;
}
