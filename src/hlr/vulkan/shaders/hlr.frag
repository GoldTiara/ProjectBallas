// SPDX-License-Identifier: GPL-3.0-or-later
#version 450

layout(set = 0, binding = 0) uniform sampler2D tex;
layout(set = 2, binding = 0) uniform sampler2D env;  // a MatFX environment map

layout(push_constant) uniform Params {
  mat4 mvp;
  vec4 material;
  vec4 flags;
  vec4 depth;  // z: environment map coefficient
  vec4 fog;    // w: the developer view (hlr_vulkan.h, DebugView)
} p;

// With the GS depth output on, a second target gets the depth the PS2 would
// have drawn each fragment with, for merging into the PS2 renderer's frame.
layout(constant_id = 0) const bool kGsDepth = false;

layout(location = 0) in vec2 in_uv;
layout(location = 1) in vec4 in_colour;
layout(location = 2) in vec3 in_view_normal;
layout(location = 3) in vec4 in_fog;
layout(location = 4) in vec4 in_debug;
layout(location = 5) in vec3 in_light;
layout(location = 0) out vec4 out_colour;
layout(location = 1) out uint out_gs_depth;

// The developer views (DebugView in hlr_vulkan.h).
const int kViewFinal = 0, kViewAlbedo = 1, kViewTexture = 2, kViewNormals = 6, kViewMatcap = 7, kViewUv = 8,
          kViewDepth = 9, kViewFog = 10, kViewReflection = 11, kViewMipLevel = 12, kViewDraws = 13, kViewAlpha = 15;

vec2 sphere_map_uv() {
  const float n = length(in_view_normal);
  return n > 0.0 ? in_view_normal.xy / n * vec2(0.5, -0.5) + 0.5 : vec2(0.5);
}

vec3 debug_colour(int view, vec4 texel, vec4 c) {
  // Camera space has y up (see sphere_map_uv) and the camera looking down
  // +z; normals are turned to face it, since the PS2 draws both sides.
  vec3 n = length(in_view_normal) > 0.0 ? normalize(in_view_normal) : vec3(0.0, 0.0, -1.0);
  if (n.z > 0.0) n = -n;
  switch (view) {
    case kViewAlbedo: return texel.rgb * p.material.rgb;
    case kViewTexture: return texel.rgb;
    case kViewNormals: return n * 0.5 + 0.5;
    case kViewMatcap: {
      const vec3 l = normalize(vec3(-0.5, 0.6, -0.6));
      const vec3 h = normalize(l + vec3(0.0, 0.0, -1.0));
      const float diffuse = max(dot(n, l), 0.0);
      const float spec = pow(max(dot(n, h), 0.0), 40.0) * 0.35;
      const float rim = pow(1.0 - abs(n.z), 3.0) * 0.25;
      return vec3(0.78, 0.76, 0.72) * (0.18 + 0.82 * diffuse) + spec + rim;
    }
    case kViewUv: return vec3(fract(in_uv), 0.0);
    case kViewDepth: return vec3(1.0 - clamp(log2(max(1.0 / gl_FragCoord.w, 1.0)) / 11.0, 0.0, 1.0));
    case kViewFog: return vec3(1.0 - in_fog.a);
    case kViewReflection:
      return p.depth.z > 0.0 ? texture(env, sphere_map_uv()).rgb * p.depth.z : vec3(0.0);
    case kViewMipLevel: {
      if (p.flags.y < 0.5) return vec3(0.3);
      const vec3 ramp[5] = vec3[](vec3(0.1, 0.2, 1.0), vec3(0.1, 0.9, 1.0), vec3(0.2, 0.9, 0.2), vec3(1.0, 0.9, 0.1),
                                  vec3(1.0, 0.15, 0.1));
      const float lod = clamp(textureQueryLod(tex, in_uv).x, 0.0, 4.0);
      return mix(ramp[int(floor(lod))], ramp[min(int(floor(lod)) + 1, 4)], fract(lod));
    }
    case kViewDraws: {
      uint h = floatBitsToUint(p.mvp[3].x) * 73856093u ^ floatBitsToUint(p.mvp[3].y) * 19349663u ^
               floatBitsToUint(p.mvp[3].z) * 83492791u ^ floatBitsToUint(dot(p.material, vec4(1.0, 3.0, 7.0, 11.0))) *
               2654435761u;
      h ^= h >> 15;
      h *= 2246822519u;
      h ^= h >> 13;
      return 0.25 + 0.75 * vec3(h & 255u, (h >> 8) & 255u, (h >> 16) & 255u) / 255.0;
    }
    case kViewAlpha: return vec3(c.a);
    default: return clamp(in_debug.rgb, 0.0, 1.0);  // computed per vertex
  }
}

void main() {
  vec4 c = in_colour;
  const vec4 texel = p.flags.y > 0.5 ? texture(tex, in_uv) : vec4(1.0);
  c *= texel;
  // Alpha test: keep alpha >= z when z > 0 (cut-out meshes), alpha < -z
  // when z < 0 (their fringe, drawn afterwards without depth writes).
  if (p.flags.z > 0.0 ? c.a < p.flags.z : (p.flags.z < 0.0 && c.a >= -p.flags.z)) discard;
  if (p.depth.z > 0.0) {
    // RenderWare's environment map: a sphere map looked up with the
    // normal in camera space, added in proportion to the coefficient and
    // to the light on the surface, so cars in shade barely reflect.
    c.rgb = min(c.rgb + texture(env, sphere_map_uv()).rgb * p.depth.z * in_light, vec3(1.0));
  }
  c.rgb = mix(in_fog.rgb, c.rgb, in_fog.a);
  const int view = int(p.fog.w + 0.5);
  if (view != kViewFinal) c.rgb = debug_colour(view, texel, c);
  out_colour = c;  // alpha matters to the translucent pipelines only
  // gl_FragCoord.w is 1 / the view distance.
  if (kGsDepth) out_gs_depth = uint(clamp(p.depth.x * gl_FragCoord.w + p.depth.y, 1.0, 4294967040.0));
}
