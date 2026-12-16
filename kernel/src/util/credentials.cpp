// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
#include "util/credentials.hpp"

#include <windows.h>
#include <wincrypt.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#include "core/paths.hpp"
#include "util/json.hpp"

namespace vmb::credentials {

namespace {

Json read_store(const Paths& paths) {
  std::ifstream in(paths.credentials, std::ios::binary);
  if (!in) return Json::object();
  std::ostringstream buffer;
  buffer << in.rdbuf();
  try {
    const Json parsed = Json::parse(buffer.str());
    return parsed.is_object() ? parsed : Json::object();
  } catch (...) {
    return Json::object();
  }
}

bool write_store(const Paths& paths, const Json& store, std::string* error) {
  std::error_code ec;
  std::filesystem::create_directories(paths.config_dir, ec);
  if (ec) {
    if (error != nullptr) *error = "cannot create config directory: " + ec.message();
    return false;
  }
  std::ofstream out(paths.credentials, std::ios::binary | std::ios::trunc);
  if (!out) {
    if (error != nullptr) *error = "cannot open credentials.dat for writing";
    return false;
  }
  out << store.dump(2);
  return true;
}

std::optional<std::string> protect(const std::string& plain) {
  DATA_BLOB input{};
  input.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()));
  input.cbData = static_cast<DWORD>(plain.size());
  DATA_BLOB output{};
  if (::CryptProtectData(&input, L"vmbridge credential", nullptr, nullptr, nullptr,
                         CRYPTPROTECT_UI_FORBIDDEN, &output) == 0) {
    return std::nullopt;
  }
  DWORD encoded_size = 0;
  if (::CryptBinaryToStringA(output.pbData, output.cbData,
                             CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr,
                             &encoded_size) == 0) {
    ::LocalFree(output.pbData);
    return std::nullopt;
  }
  std::string encoded(encoded_size, '\0');
  if (::CryptBinaryToStringA(output.pbData, output.cbData,
                             CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                             encoded.data(), &encoded_size) == 0) {
    ::LocalFree(output.pbData);
    return std::nullopt;
  }
  ::LocalFree(output.pbData);
  encoded.resize(encoded_size);
  while (!encoded.empty() &&
         (encoded.back() == '\r' || encoded.back() == '\n' || encoded.back() == '\0')) {
    encoded.pop_back();
  }
  return encoded;
}

std::optional<std::string> unprotect(const std::string& encoded) {
  DWORD binary_size = 0;
  if (::CryptStringToBinaryA(encoded.c_str(), static_cast<DWORD>(encoded.size()),
                             CRYPT_STRING_BASE64, nullptr, &binary_size, nullptr,
                             nullptr) == 0) {
    return std::nullopt;
  }
  std::vector<BYTE> binary(binary_size);
  if (::CryptStringToBinaryA(encoded.c_str(), static_cast<DWORD>(encoded.size()),
                             CRYPT_STRING_BASE64, binary.data(), &binary_size, nullptr,
                             nullptr) == 0) {
    return std::nullopt;
  }
  DATA_BLOB input{};
  input.pbData = binary.data();
  input.cbData = binary_size;
  DATA_BLOB output{};
  if (::CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr,
                           CRYPTPROTECT_UI_FORBIDDEN, &output) == 0) {
    return std::nullopt;
  }
  std::string plain(reinterpret_cast<const char*>(output.pbData), output.cbData);
  ::LocalFree(output.pbData);
  return plain;
}

}  // namespace

bool save(const Paths& paths, const std::string& key, const std::string& value,
          std::string* error) {
  const auto encrypted = protect(value);
  if (!encrypted.has_value()) {
    if (error != nullptr) {
      *error = "DPAPI encryption failed (Win32 error " +
               std::to_string(::GetLastError()) + ")";
    }
    return false;
  }
  Json store = read_store(paths);
  store[key] = *encrypted;
  return write_store(paths, store, error);
}

std::optional<std::string> load(const Paths& paths, const std::string& key) {
  const Json store = read_store(paths);
  if (!store.contains(key) || !store[key].is_string()) return std::nullopt;
  return unprotect(store[key].get<std::string>());
}

bool erase(const Paths& paths, const std::string& key) {
  Json store = read_store(paths);
  if (!store.contains(key)) return true;
  store.erase(key);
  return write_store(paths, store, nullptr);
}

}  // namespace vmb::credentials
