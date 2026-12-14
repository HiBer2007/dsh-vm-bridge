// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace vmb {

// Minimal argv parser for a `vmbridge <group> <verb> [options...]` surface.
//
// Grammar:
//   --name=value        option with value
//   --name value        option with value (unless `name` is a known switch)
//   --flag              boolean switch from the known-switch set
//   bare tokens         positionals
//
// Ambiguity is resolved with a fixed switch whitelist so that
// `vm stop --force <id>` never swallows `<id>` into `--force`.
class Args {
 public:
  static Args parse(const std::vector<std::string>& argv, std::size_t begin,
                    const std::set<std::string>& switch_names);

  bool has(const std::string& name) const;
  bool flag(const std::string& name) const;
  std::string get(const std::string& name, const std::string& fallback = {}) const;
  std::optional<std::string> maybe(const std::string& name) const;
  std::vector<std::string> all(const std::string& name) const;
  int get_int(const std::string& name, int fallback) const;
  std::int64_t get_int64(const std::string& name, std::int64_t fallback) const;

  const std::vector<std::string>& positionals() const { return positionals_; }
  const std::map<std::string, std::vector<std::string>>& options() const { return options_; }

  // All option keys in insertion order of first appearance.
  std::vector<std::string> option_keys() const;

  // Record an option value programmatically (used to lift a positional id into
  // the uniform option space).
  void set_option(const std::string& name, const std::string& value);

  // Rebuilds an equivalent argument vector: positionals, then options, then
  // switches. Used to replay a refused command under an elevated token.
  std::vector<std::string> to_tokens() const;

 private:
  std::vector<std::string> positionals_;
  std::map<std::string, std::vector<std::string>> options_;
  std::set<std::string> switches_;
};

// The canonical switch whitelist shared by CLI and MCP surfaces.
const std::set<std::string>& common_switch_names();

}  // namespace vmb
