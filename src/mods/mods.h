// SPDX-License-Identifier: GPL-3.0-or-later
//
// Community mods: discovery, manifests and load order. See docs/MODS.md.
//
// A mod is a directory under the mods folder with a mod.ini manifest. Nothing
// is loaded from it yet: this layer finds mods, checks that they fit this
// build and this game version, and decides the order they apply in, so the
// launcher can show them and the runner can report what it would load. The
// content kinds a manifest declares (replacement files, native code) are
// applied by later phases.
#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace ballas::mods {

// Version of the mod interface. A mod states the version it was written for
// and loads only when it matches.
inline constexpr int kApiVersion = 1;

struct Manifest {
  std::string id;  // lowercase letters, digits, '-', '_' and '.'
  std::string name;
  std::string version;
  std::string author;
  std::string description;
  int api = 0;
  // Disc serials the mod supports (e.g. SLUS-20946); empty means any.
  std::vector<std::string> games;
  std::vector<std::string> requires_;   // ids that must load before this one
  std::vector<std::string> conflicts;   // ids that cannot load with this one
  // Content.
  std::string files_dir;  // replacement files for the disc, relative to dir
  std::string native;     // shared library with native hooks, relative to dir
  // Where it was found.
  std::string dir;
};

bool valid_mod_id(std::string_view id);
// Parses a manifest's text. dir is recorded and used for relative paths.
bool parse_manifest(std::string_view text, const std::string& dir, Manifest& out, std::string* err);

struct Scan {
  std::vector<Manifest> mods;       // sorted by id
  std::vector<std::string> errors;  // directories that are not usable mods
};
// Looks at every directory directly under mods_dir. A missing mods_dir is an
// empty scan.
Scan scan(const std::string& mods_dir);

struct Problem {
  std::string id;      // the enabled mod left out
  std::string reason;  // e.g. "not installed"
};
struct Plan {
  std::vector<const Manifest*> load;  // in load order
  std::vector<Problem> problems;      // enabled mods left out, and why
};
// Decides which of the enabled mods (in the user's order) load for a game
// with the given disc serial (empty: not known yet, so not checked). A mod is
// left out when it is not installed, targets another API or game, conflicts
// with a mod already loading, or requires a mod that does not load before it.
Plan plan(const Scan& scan, const std::vector<std::string>& enabled, std::string_view serial);

}  // namespace ballas::mods
