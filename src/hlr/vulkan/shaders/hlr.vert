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
  vec4 fog;       // x: 1 if the draw is fogged; y: 1 for the building pipeline's prelight; z: 1 with night colours;
                  // w: the developer view (hlr_vulkan.h, DebugView)
} p;

// The frame's globals come first: the fog colour (w: 1 if the world is
// fogged); the fog and far planes (x, y), the building pipeline's day/night
// balance (z) and night alpha weight (w); its ambient colour (xyz, as
// byte / 255.1). Every item's data for the
// frame follows, from index flags.w: the ambient light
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
layout(location = 3) out vec4 out_fog;          // the fog colour, and how much of the fragment is kept (a)
layout(location = 4) out vec4 out_debug;        // the developer views computed per vertex
layout(location = 5) out vec3 out_light;        // the light on a lit vertex (1 when unlit), which scales reflections

// Developer views computed here (DebugView in hlr_vulkan.h).
const int kViewLighting = 3, kViewPrelight = 4, kViewNight = 5, kViewPipelines = 14;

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
  // RenderWare's linear fog: none before the camera's fog plane, all of
  // the fog colour at its far plane.
  const vec4 fog_colour = items.data[0];
  const vec2 planes = items.data[1].xy;
  out_fog = vec4(fog_colour.rgb, 1.0);
  if (p.fog.x > 0.5 && fog_colour.w > 0.5 && planes.y > planes.x)
    out_fog.a = clamp((planes.y - gl_Position.w) / (planes.y - planes.x), 0.0, 1.0);
  vec4 c = p.flags.x > 0.5 ? min(in_colour * 2.0, vec4(1.0)) : vec4(1.0);
  vec4 material = p.material;
  if (p.fog.y > 0.5) {
    // The building pipeline's VU program, in bytes: the prelight (day and
    // night blended by the balance, the alpha by its own weight) times the
    // material colour, plus the ambient colour times the material's ambient
    // coefficient, clamped to 255. The material colour is scaled by 1/507
    // when textured (the GS then doubles it: 128 is 1.0) and 1/255 when
    // not, so the prelight comes out at byte / 255 either way; the ambient
    // does not, and counts twice as much on textured meshes.
    const vec4 dn = items.data[1];
    const vec4 weight = p.fog.z > 0.5 ? vec4(dn.zzz, dn.w) : vec4(0.0);
    const vec4 prelight = mix(in_colour, in_night, weight);
    const bool textured = p.flags.y > 0.5;
    const vec3 ambient = items.data[2].rgb * 255.0 * p.depth.w / (textured ? 128.0 : 255.0);
    c.rgb = min(prelight.rgb * p.material.rgb + ambient, vec3(textured ? 255.0 / 128.0 : 1.0));
    c.a = prelight.a * p.material.a;
    material = vec4(1.0);
  }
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
  out_light = ambient.w > 0.5 ? c.rgb : vec3(1.0);
  out_colour = c * material;

  const int view = int(p.fog.w + 0.5);
  out_debug = vec4(0.0, 0.0, 0.0, 1.0);
  if (view == kViewLighting) {
    out_debug.rgb = c.rgb;
  } else if (view == kViewPrelight) {
    out_debug.rgb = p.flags.x > 0.5 ? in_colour.rgb * 2.0 : vec3(1.0);
  } else if (view == kViewNight) {
    out_debug.rgb = p.fog.z > 0.5 ? in_night.rgb * 2.0 : vec3(0.0);
  } else if (view == kViewPipelines) {
#ifdef SKINNED
    out_debug.rgb = vec3(0.9, 0.2, 0.9);
#else
    out_debug.rgb = p.fog.y > 0.5 ? vec3(1.0, 0.6, 0.15) : ambient.w > 0.5 ? vec3(0.2, 0.85, 0.95) : vec3(0.5);
#endif
  }
}
