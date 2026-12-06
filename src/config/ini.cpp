// SPDX-License-Identifier: GPL-3.0-or-later
#include "config/ini.h"

#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace ballas::config {

namespace {

std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}

bool needs_quotes(std::string_view v) {
  return !v.empty() && (v.front() == ' ' || v.back() == ' ' || v.front() == '"' || v.front() == '#' || v.front() == ';');
}

}  // namespace

bool Ini::parse(std::string_view text, std::string* err) {
  std::string current;
  int line_no = 0;
  while (!text.empty()) {
    const size_t nl = text.find('\n');
    std::string_view line = text.substr(0, nl);
    text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
    ++line_no;
    line = trim(line);
    if (line.empty() || line.front() == '#' || line.front() == ';') continue;
    if (line.front() == '[') {
      if (line.back() != ']') {
        if (err) *err = "line " + std::to_string(line_no) + ": unterminated section header";
        return false;
      }
      current = std::string(trim(line.substr(1, line.size() - 2)));
      section_rw(current);
      continue;
    }
    const size_t eq = line.find('=');
    if (eq == std::string_view::npos) {
      if (err) *err = "line " + std::to_string(line_no) + ": expected key = value";
      return false;
    }
    const std::string_view key = trim(line.substr(0, eq));
    std::string_view value = trim(line.substr(eq + 1));
    if (key.empty()) {
      if (err) *err = "line " + std::to_string(line_no) + ": empty key";
      return false;
    }
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') value = value.substr(1, value.size() - 2);
    set(current, key, value);
  }
  return true;
}

bool Ini::load(const std::string& path, std::string* err) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    if (err) *err = path + ": " + std::strerror(errno);
    return false;
  }
  std::stringstream ss;
  ss << in.rdbuf();
  std::string perr;
  if (!parse(ss.str(), &perr)) {
    if (err) *err = path + ": " + perr;
    return false;
  }
  return true;
}

std::string Ini::str() const {
  std::string out;
  for (const Section& s : sections_) {
    if (s.entries.empty() && s.name.empty()) continue;
    if (!s.name.empty()) {
      if (!out.empty()) out += '\n';
      out += '[' + s.name + "]\n";
    }
    for (const Entry& e : s.entries) {
      out += e.key + " = ";
      out += needs_quotes(e.value) ? '"' + e.value + '"' : e.value;
      out += '\n';
    }
  }
  return out;
}

bool Ini::save(const std::string& path, std::string* err) const {
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path p(path);
  if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
  const std::string tmp = path + ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    const std::string text = str();
    if (!out || !out.write(text.data(), std::streamsize(text.size()))) {
      if (err) *err = tmp + ": cannot write";
      return false;
    }
  }
  fs::rename(tmp, p, ec);
  if (ec) {
    if (err) *err = path + ": " + ec.message();
    return false;
  }
  return true;
}

const Ini::Section* Ini::section(std::string_view name) const {
  for (const Section& s : sections_)
    if (s.name == name) return &s;
  return nullptr;
}

Ini::Section& Ini::section_rw(std::string_view name) {
  for (Section& s : sections_)
    if (s.name == name) return s;
  sections_.push_back({std::string(name), {}});
  return sections_.back();
}

std::optional<std::string> Ini::get(std::string_view sec, std::string_view key) const {
  if (const Section* s = section(sec))
    for (const Entry& e : s->entries)
      if (e.key == key) return e.value;
  return std::nullopt;
}

std::string Ini::get_or(std::string_view sec, std::string_view key, std::string_view fallback) const {
  auto v = get(sec, key);
  return v ? *v : std::string(fallback);
}

bool Ini::get_bool(std::string_view sec, std::string_view key, bool fallback) const {
  auto v = get(sec, key);
  if (!v) return fallback;
  if (*v == "true" || *v == "yes" || *v == "on" || *v == "1") return true;
  if (*v == "false" || *v == "no" || *v == "off" || *v == "0") return false;
  return fallback;
}

int Ini::get_int(std::string_view sec, std::string_view key, int fallback) const {
  auto v = get(sec, key);
  if (!v) return fallback;
  int out = 0;
  const auto [p, ec] = std::from_chars(v->data(), v->data() + v->size(), out);
  return ec == std::errc{} && p == v->data() + v->size() ? out : fallback;
}

void Ini::set(std::string_view sec, std::string_view key, std::string_view value) {
  Section& s = section_rw(sec);
  for (Entry& e : s.entries)
    if (e.key == key) {
      e.value = std::string(value);
      return;
    }
  s.entries.push_back({std::string(key), std::string(value)});
}

}  // namespace ballas::config
