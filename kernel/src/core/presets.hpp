// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "core/store.hpp"
#include "util/json.hpp"

namespace vmb {

struct Paths;

// Everything a caller must supply to register a preset disk. `source_path` is
// the image to import (or the freshly exported disk when sealing a VM).
struct PresetInput {
  std::string id;          // namespace:name
  std::string title;
  std::string summary;     // one line
  std::string detail;      // markdown-ish long description
  std::string os;
  std::string arch;
  std::string format;
  std::string version;
  std::vector<std::string> tags;
  std::vector<std::string> backend_compat;
  std::string source_path;
};

struct ParsedPresetId {
  std::string ns;
  std::string name;
};

// `namespace:name`, both segments non-empty, characters limited to a safe set.
std::optional<ParsedPresetId> parse_preset_id(const std::string& id);

// Enforces the documented required fields (id, title, summary, detail) and the
// id shape. Throws PRESET_REQUIRED_FIELDS carrying every missing field.
void validate_preset_input(const PresetInput& input);

std::filesystem::path preset_storage_dir(const Paths& paths);

// Deterministic on-disk name derived from the id, so `namespace:name` cannot
// escape the storage directory or collide with a different namespace.
std::filesystem::path preset_storage_path(const Paths& paths, const std::string& id,
                                          const std::string& format);

// Read-only hardening: READONLY attribute plus a DENY-write ACE for Everyone.
// Returns false when the DACL step is refused (the hash check still protects the
// file, so this is hardening rather than the guarantee).
bool make_read_only(const std::filesystem::path& path);
bool clear_read_only(const std::filesystem::path& path);

// Re-hashes the file and compares it with the recorded digest and size.
bool verify_preset_file(const PresetRecord& preset, std::string* error);

// Copies the source image into the preset store, hashes it, marks it read-only
// and inserts the row. Rejects duplicate ids.
PresetRecord register_preset(Store& store, const Paths& paths, const PresetInput& input);

// Removes the row and the image. The caller is responsible for the reference
// check (see Store::vm_count_by_preset).
bool remove_preset(Store& store, const Paths& paths, const std::string& id);

}  // namespace vmb
