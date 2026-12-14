// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "core/i18n.hpp"

#include <fstream>
#include <sstream>

#include "core/paths.hpp"
#include "util/text.hpp"

namespace vmb {

namespace {
Json read_json_file(const std::filesystem::path& path) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) return Json::object();
  std::ifstream in(path, std::ios::binary);
  if (!in) return Json::object();
  std::ostringstream buffer;
  buffer << in.rdbuf();
  try {
    return Json::parse(buffer.str());
  } catch (...) {
    return Json::object();
  }
}

const Json* walk(const Json& root, const std::string& key) {
  const Json* node = &root;
  for (const auto& segment : text::split(key, '.')) {
    if (!node->is_object()) return nullptr;
    const auto it = node->find(segment);
    if (it == node->end()) return nullptr;
    node = &*it;
  }
  return node;
}
}  // namespace

I18n& I18n::instance() {
  static I18n i18n;
  return i18n;
}

void I18n::load(const std::filesystem::path& i18n_dir, const std::string& lang) {
  lang_ = lang.empty() ? "en" : lang;
  base_ = read_json_file(i18n_dir / "en.json");
  if (lang_ == "en") {
    current_ = base_;
  } else {
    current_ = read_json_file(i18n_dir / (lang_ + ".json"));
  }
  if (!base_.is_object()) base_ = Json::object();
  if (!current_.is_object()) current_ = Json::object();
}

std::string I18n::lookup(const std::string& key) const {
  if (const Json* hit = walk(current_, key); hit != nullptr && hit->is_string()) {
    return hit->get<std::string>();
  }
  if (const Json* hit = walk(base_, key); hit != nullptr && hit->is_string()) {
    return hit->get<std::string>();
  }
  return {};
}

std::string I18n::t(const std::string& key, const std::string& fallback) const {
  const std::string hit = lookup(key);
  if (!hit.empty()) return hit;
  return fallback.empty() ? key : fallback;
}

std::string I18n::tf(const std::string& key,
                     const std::map<std::string, std::string>& params,
                     const std::string& fallback) const {
  std::string pattern = t(key, fallback);
  for (const auto& [name, value] : params) {
    pattern = text::replace_all(std::move(pattern), "{" + name + "}", value);
  }
  return pattern;
}

Json I18n::translate_tree(const Json& value) const {
  if (value.is_string()) {
    const std::string translated = lookup(value.get<std::string>());
    return translated.empty() ? value : Json(translated);
  }
  if (value.is_array()) {
    Json out = Json::array();
    for (const auto& item : value) out.push_back(translate_tree(item));
    return out;
  }
  if (value.is_object()) {
    Json out = Json::object();
    for (const auto& [k, v] : value.items()) out[k] = translate_tree(v);
    return out;
  }
  return value;
}

}  // namespace vmb
