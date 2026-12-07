// SPDX-License-Identifier: GPL-3.0-or-later
//
// Reads the bones of a skinned atomic (the game's peds) as RenderWare's
// RpSkin and RpHAnim plugins keep them, and turns them into the matrices a
// vertex shader needs. Layouts are in game/sa_engine.h.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "hlr/guest.h"

namespace ballas::hlr {

// One bone's skinning matrix in RenderWare's row form: rows right, up, at,
// position, so a point p goes to p.x * m[0] + p.y * m[1] + p.z * m[2] + m[3].
struct BoneMatrix {
  float m[4][3] = {};
};

constexpr uint32_t kMaxBones = 64;

// For each bone b of the atomic's skin, the matrix that takes a vertex from
// the geometry's space (the bind pose) to the world: the skin's inverse bind
// matrix of b, then the hierarchy's world matrix of node b. A vertex is the
// sum over its weights of weight * (vertex * bones[index]).
bool read_skin_bones(const Guest& g, uint32_t atomic, std::vector<BoneMatrix>& bones, std::string& error);

// p * m for a point (w = 1).
inline void transform_point(const BoneMatrix& b, const float p[3], float out[3]) {
  for (int c = 0; c < 3; ++c) out[c] = p[0] * b.m[0][c] + p[1] * b.m[1][c] + p[2] * b.m[2][c] + b.m[3][c];
}

}  // namespace ballas::hlr
