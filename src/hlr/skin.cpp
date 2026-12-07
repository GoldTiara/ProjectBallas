// SPDX-License-Identifier: GPL-3.0-or-later
#include "hlr/skin.h"

#include "game/sa_engine.h"

namespace ballas::hlr {

namespace off = game::sa::off;

namespace {

// RwMatrix in guest memory: right, flags, up, pad, at, pad, pos, pad.
BoneMatrix read_matrix(const Guest& g, uint32_t a) {
  BoneMatrix m;
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 3; ++c) m.m[r][c] = g.f32(a + 16 * r + 4 * c);
  return m;
}

// a then b: p * a * b.
BoneMatrix multiply(const BoneMatrix& a, const BoneMatrix& b) {
  BoneMatrix o;
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 3; ++c) {
      o.m[r][c] = a.m[r][0] * b.m[0][c] + a.m[r][1] * b.m[1][c] + a.m[r][2] * b.m[2][c];
      if (r == 3) o.m[r][c] += b.m[3][c];
    }
  return o;
}

}  // namespace

bool read_skin_bones(const Guest& g, uint32_t atomic, std::vector<BoneMatrix>& bones, std::string& error) {
  bones.clear();
  if (!g.valid(atomic, off::kAtomicHierarchy + 4)) { error = "atomic out of memory"; return false; }
  const uint32_t geometry = g.u32(atomic + off::kAtomicGeometry);
  const uint32_t hierarchy = g.u32(atomic + off::kAtomicHierarchy);
  if (!g.valid(geometry, off::kGeometrySkin + 4)) { error = "no geometry"; return false; }
  const uint32_t skin = g.u32(geometry + off::kGeometrySkin);
  if (!g.valid(skin, off::kSkinInverseBind + 4)) { error = "geometry has no skin"; return false; }
  if (!g.valid(hierarchy, off::kHierarchyMatrices + 4)) { error = "atomic has no hierarchy"; return false; }
  const uint32_t n = g.u32(skin + off::kSkinNumBones);
  const uint32_t nodes = g.u32(hierarchy + off::kHierarchyNumNodes);
  if (n == 0 || n > kMaxBones || n > nodes) { error = "bad bone count"; return false; }
  const uint32_t inverse = g.u32(skin + off::kSkinInverseBind);
  const uint32_t ltm = g.u32(hierarchy + off::kHierarchyMatrices);
  if (!g.valid(inverse, 64 * n) || !g.valid(ltm, 64 * n)) { error = "bone matrices out of memory"; return false; }
  bones.resize(n);
  for (uint32_t b = 0; b < n; ++b) bones[b] = multiply(read_matrix(g, inverse + 64 * b), read_matrix(g, ltm + 64 * b));
  return true;
}

}  // namespace ballas::hlr
