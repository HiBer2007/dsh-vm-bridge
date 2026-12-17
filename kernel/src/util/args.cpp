// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "util/args.hpp"

#include "util/error.hpp"
#include "util/text.hpp"

namespace vmb {

const std::set<std::string>& common_switch_names() {
  static const std::set<std::string> kSwitches = {
      "force", "purge", "yes", "all", "json", "daemon", "sandbox-only",
      "remote", "verbose", "confirm", "dry-run", "wait", "quiet", "help",
      "version", "keep-disk", "no-wipe", "pretty", "start", "immediate",
      "available-only", "include-unavailable", "stream", "sandbox",
      "privilege-elevated", "as-user", "insecure", "overwrite", "double",
      "clear",
  };
  return kSwitches;
}

Args Args::parse(const std::vector<std::string>& argv, std::size_t begin,
                 const std::set<std::string>& switch_names) {
  Args out;
  std::size_t i = begin;
  while (i < argv.size()) {
    const std::string& token = argv[i];
    if (text::starts_with(token, "--") && token.size() > 2) {
      std::string body = token.substr(2);
      const auto eq = body.find('=');
      if (eq != std::string::npos) {
        const std::string key = body.substr(0, eq);
        out.options_[key].push_back(body.substr(eq + 1));
        ++i;
        continue;
      }
      if (switch_names.count(body) != 0) {
        out.switches_.insert(body);
        ++i;
        continue;
      }
      // `--key value` requires a following non-option token.
      if (i + 1 >= argv.size()) {
        fail(ErrorCode::InvalidArgument, "Option --" + body + " requires a value",
             {{"option", body}});
      }
      out.options_[body].push_back(argv[i + 1]);
      i += 2;
      continue;
    }
    if (token == "--") {
      for (std::size_t j = i + 1; j < argv.size(); ++j) out.positionals_.push_back(argv[j]);
      break;
    }
    if (!token.empty() && token.front() == '-') {
      fail(ErrorCode::InvalidArgument, "Unknown option: " + token, {{"option", token}});
    }
    out.positionals_.push_back(token);
    ++i;
  }
  return out;
}

bool Args::has(const std::string& name) const {
  return options_.count(name) != 0 || switches_.count(name) != 0;
}

bool Args::flag(const std::string& name) const {
  if (switches_.count(name) != 0) return true;
  const auto it = options_.find(name);
  if (it == options_.end() || it->second.empty()) return false;
  const std::string v = text::to_lower(it->second.back());
  return v == "1" || v == "true" || v == "yes" || v == "on";
}

std::string Args::get(const std::string& name, const std::string& fallback) const {
  return maybe(name).value_or(fallback);
}

std::optional<std::string> Args::maybe(const std::string& name) const {
  const auto it = options_.find(name);
  if (it == options_.end() || it->second.empty()) return std::nullopt;
  return it->second.back();
}

std::vector<std::string> Args::all(const std::string& name) const {
  const auto it = options_.find(name);
  if (it == options_.end()) return {};
  return it->second;
}

int Args::get_int(const std::string& name, int fallback) const {
  const auto v = maybe(name);
  if (!v || v->empty()) return fallback;
  try {
    return std::stoi(*v);
  } catch (...) {
    fail(ErrorCode::InvalidArgument, "Option --" + name + " must be an integer",
         {{"option", name}, {"value", *v}});
  }
}

std::int64_t Args::get_int64(const std::string& name, std::int64_t fallback) const {
  const auto v = maybe(name);
  if (!v || v->empty()) return fallback;
  try {
    return std::stoll(*v);
  } catch (...) {
    fail(ErrorCode::InvalidArgument, "Option --" + name + " must be an integer",
         {{"option", name}, {"value", *v}});
  }
}

std::vector<std::string> Args::option_keys() const {
  std::vector<std::string> keys;
  keys.reserve(options_.size());
  for (const auto& [k, _] : options_) keys.push_back(k);
  return keys;
}

void Args::set_option(const std::string& name, const std::string& value) {
  options_[name].push_back(value);
}

std::vector<std::string> Args::to_tokens() const {
  std::vector<std::string> tokens = positionals_;
  for (const auto& [name, values] : options_) {
    for (const auto& value : values) {
      tokens.push_back("--" + name);
      tokens.push_back(value);
    }
  }
  for (const auto& name : switches_) {
    tokens.push_back("--" + name);
  }
  return tokens;
}

}  // namespace vmb
