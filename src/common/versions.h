// SPDX-License-Identifier: GPL-3.0-or-later
//
// Known executable versions. Only hashes (metadata) are stored, never the
// executable. The recompiler will require a known version because the function
// map depends on exact addresses.
#pragma once
#include <string_view>

namespace ballas {

struct KnownVersion {
  std::string_view sha1;
  std::string_view serial;
  std::string_view region;
  std::string_view disc_version;  // VER field of SYSTEM.CNF
  std::string_view notes;
};

inline constexpr KnownVersion kKnownVersions[] = {
    {"5a4edc609864c9058ddfe9c7c4fa29a589236d32", "SLUS-20946", "NTSC-U", "3.00",
     "Primary project target."},
};

inline const KnownVersion* find_known_version(std::string_view sha1) {
  for (const auto& v : kKnownVersions)
    if (v.sha1 == sha1) return &v;
  return nullptr;
}

}  // namespace ballas
