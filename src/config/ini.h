// SPDX-License-Identifier: GPL-3.0-or-later
//
// Minimal INI files, used for the settings and for mod manifests:
//
//   # comment
//   [section]
//   key = value
//
// Keys before the first section belong to the section "". Section and key
// names are case-sensitive; values are trimmed and may be wrapped in double
// quotes to keep leading or trailing spaces. Section and key order is
// preserved when a file is written back, and keys this version does not know
// survive; comments do not.
#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ballas::config {

class Ini {
 public:
  struct Entry {
    std::string key, value;
  };
  struct Section {
    std::string name;
    std::vector<Entry> entries;
  };

  // Parses text. On a malformed line, returns false with "line N: ..." in
  // *err; lines before it are kept.
  bool parse(std::string_view text, std::string* err = nullptr);
  bool load(const std::string& path, std::string* err = nullptr);
  std::string str() const;
  // Writes through a temporary file and a rename, so a crash never leaves a
  // half-written file.
  bool save(const std::string& path, std::string* err = nullptr) const;

  std::optional<std::string> get(std::string_view section, std::string_view key) const;
  std::string get_or(std::string_view section, std::string_view key, std::string_view fallback) const;
  // true/false, yes/no, on/off, 1/0. Anything else gives the fallback.
  bool get_bool(std::string_view section, std::string_view key, bool fallback) const;
  int get_int(std::string_view section, std::string_view key, int fallback) const;

  void set(std::string_view section, std::string_view key, std::string_view value);
  void set_bool(std::string_view section, std::string_view key, bool value) { set(section, key, value ? "true" : "false"); }
  void set_int(std::string_view section, std::string_view key, int value) { set(section, key, std::to_string(value)); }

  const Section* section(std::string_view name) const;
  const std::vector<Section>& sections() const { return sections_; }

 private:
  Section& section_rw(std::string_view name);
  std::vector<Section> sections_;
};

}  // namespace ballas::config
