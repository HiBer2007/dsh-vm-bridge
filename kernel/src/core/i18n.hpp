// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#pragma once

#include <filesystem>
#include <map>
#include <string>

#include "util/json.hpp"

namespace vmb {

// Loads `res/i18n/<lang>.json` over an English base and resolves keys with a
// `{placeholder}` formatter. Missing files and keys fall back to English, then
// to the literal fallback supplied by the caller, so a broken resource file can
// never blank out a message.
class I18n {
 public:
  static I18n& instance();

  void load(const std::filesystem::path& i18n_dir, const std::string& lang);

  const std::string& lang() const { return lang_; }
  std::string t(const std::string& key, const std::string& fallback = {}) const;
  std::string tf(const std::string& key,
                 const std::map<std::string, std::string>& params,
                 const std::string& fallback = {}) const;

  // Localizes a JSON value: strings under `translate` keys are looked up.
  Json translate_tree(const Json& value) const;

 private:
  std::string lookup(const std::string& key) const;

  Json base_ = Json::object();  // en
  Json current_ = Json::object();
  std::string lang_ = "en";
};

}  // namespace vmb
