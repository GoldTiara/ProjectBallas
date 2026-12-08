// SPDX-License-Identifier: GPL-3.0-or-later
//
// The plants (grass and small plants near the player). The game hands its
// plant pipeline a list of ground triangles, and the pipeline's vertex
// program scatters cards of a plant model over each one, using the vertex
// unit's random number generator: where they go, which card, their size,
// colour and wind sway all come from that program (ENGINE_MAP.md, "Water and
// plants"). To place them exactly as the PS2 does, PlantPlacer runs the
// game's own program on a private vertex unit (its own memories and
// registers; the game's state is never touched), with a projection that
// leaves world coordinates in its output, and reads the plant cards back
// from the GIF packets it kicks.
#pragma once
#include <cstdint>
#include <memory>
#include <vector>

#include "hlr/guest.h"
#include "hlr/immediate.h"

namespace ballas::hlr {

// What a plant draw depends on besides its records.
struct PlantInputs {
  uint32_t records = 0;  // the 84-byte ground triangle records
  uint32_t count = 0;
  uint32_t table = 0;    // the plant model's cards (192 quadwords of s16)
  float camera[3] = {};  // where the plants fade from (the player's camera)
  float fade[2] = {};    // the fade: alpha = fade[0] + fade[1] * squared distance
  float wind = 0;        // the wind sway the program reads
};

// ImmediateBatch::source for plants.
constexpr uint32_t kPlantSource = 0x200;

class PlantPlacer {
 public:
  PlantPlacer();
  ~PlantPlacer();

  // Copies the plant program from the game's DMA packet for it (a tag, then
  // VIF MPG codes; sa::var::kPlantProgram) into micro memory. Done once.
  bool load_program(const Guest& g, uint32_t packet);
  bool loaded() const { return loaded_; }

  // Runs the program over the records and fills `out` with the plant cards
  // in world space (triangles, UVs, colours with 255 as full).
  bool place(const Guest& g, const PlantInputs& in, ImmediateBatch& out);

 private:
  struct Vertex {
    int32_t x = 0, y = 0, z = 0;
    float s = 0, t = 0, q = 1;
    uint8_t rgba[4] = {};
  };
  // One run of the program over `count` records from `first`, with the
  // projection `matrix` (rows for world x, y, z and the translation, as the
  // program reads them): each kicked vertex is appended to `vertices`, and
  // each strip's vertex count to `strips`.
  bool run(const Guest& g, const PlantInputs& in, uint32_t first, uint32_t count, const float matrix[4][4],
           std::vector<Vertex>& vertices, std::vector<uint32_t>& strips);
  void kick(uint32_t addr, std::vector<Vertex>& vertices, std::vector<uint32_t>& strips);

  struct State;
  std::unique_ptr<State> s_;
  bool loaded_ = false;
};

}  // namespace ballas::hlr
