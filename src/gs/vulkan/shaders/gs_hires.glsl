// SPDX-License-Identifier: GPL-3.0-or-later
//
// High-resolution shadow of GS local memory, shared by the draw and display
// shaders. Local memory stays exactly as on hardware; next to it every 16- or
// 32-bit pixel a primitive draws keeps sx x sy sub-samples (sy the scale, sx
// as many or more for frames shown wider than 4:3), stored row by row
// (index sv * sx + su), so frames and the textures made from them can be
// shown and sampled at a higher resolution.
//
// A pixel's shadow is addressed by its slot, its byte address / 2. The stamp
// of a slot records the memory value the sub-samples were drawn with; they
// describe the pixel only while memory still holds that value (a transfer or
// any other write silently invalidates them):
//   16-bit pixel: stamp = 0x80000000 | kind << 16 | value
//   32-bit pixel: stamp = value, and the stamp of slot + 1 = kStamp32 | kind
// Sub-samples hold the raw 32-bit value for 32/24-bit pixels, full colour
// (RGB8, bit 31 = alpha bit) for 16-bit colour, and the raw value for
// 16-bit depth. Kind is 0 for a pixel written as a frame, 1 as depth.

layout(std430, set = 0, binding = 6) buffer Stamps { uint stamps[]; };
layout(std430, set = 0, binding = 7) buffer Hires { uint hires[]; };

const uint kStamp32 = 0x7E000000u;
const uint kKindColour = 0u, kKindDepth = 1u;
const uint kNoSlot = 0xFFFFFFFFu;

bool psm_is32(uint psm) { return psm == PSMCT32 || psm == PSMCT24 || psm == PSMZ32 || psm == PSMZ24; }
bool psm_is16(uint psm) { return psm == PSMCT16 || psm == PSMCT16S || psm == PSMZ16 || psm == PSMZ16S; }

uint slot_of(uint psm, uint bp, uint bw, uint x, uint y) {
  if (psm_is32(psm)) return addr32(bp, bw, x, y, psm) >> 1;
  if (psm_is16(psm)) return addr16(bp, bw, x, y, psm) >> 1;
  return kNoSlot;
}

// Whether the stamps say slot `s` still describes memory value `v` of
// format `psm`, drawn as `kind`.
bool stamp_valid(uint st0, uint st1, uint psm, uint v, uint kind) {
  if (psm_is16(psm)) return st0 == (0x80000000u | (kind << 16) | v);
  if (st1 != (kStamp32 | kind)) return false;
  return psm == PSMCT24 || psm == PSMZ24 ? ((st0 ^ v) & 0xFFFFFFu) == 0u : st0 == v;
}

void stamp_write(uint s, uint psm, uint v, uint kind) {
  if (psm_is16(psm)) {
    stamps[s] = 0x80000000u | (kind << 16) | (v & 0xFFFFu);
  } else {
    stamps[s] = v;
    stamps[s + 1u] = kStamp32 | kind;
  }
}

// Marks slot `s` stale: its sub-samples read as the pixel.
void stamp_stale(uint s, uint psm) {
  if (psm_is16(psm)) stamps[s] = 0u;
  else stamps[s + 1u] = 0u;
}

// Sub-sample value standing for memory value v when no shadow is valid.
uint hires_expand(uint psm, uint v, uint kind) {
  if (psm_is16(psm) && kind == kKindColour)
    return ((v & 31u) << 3) | (((v >> 5) & 31u) << 11) | (((v >> 10) & 31u) << 19) |
           ((v & 0x8000u) != 0u ? 0x80000000u : 0u);
  return v;
}
