// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include "util/hash.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <vector>

namespace vmb::hash {

namespace {

struct AlgCloser {
  void operator()(BCRYPT_ALG_HANDLE handle) const {
    if (handle != nullptr) ::BCryptCloseAlgorithmProvider(handle, 0);
  }
};
struct HashCloser {
  void operator()(BCRYPT_HASH_HANDLE handle) const {
    if (handle != nullptr) ::BCryptDestroyHash(handle);
  }
};
using UniqueAlg = std::unique_ptr<void, AlgCloser>;
using UniqueHash = std::unique_ptr<void, HashCloser>;

std::string to_hex(const std::vector<unsigned char>& digest) {
  static const char* kHex = "0123456789abcdef";
  std::string out;
  out.reserve(digest.size() * 2);
  for (const unsigned char byte : digest) {
    out.push_back(kHex[byte >> 4]);
    out.push_back(kHex[byte & 0x0F]);
  }
  return out;
}

class Hasher {
 public:
  Hasher() {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (::BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
      return;
    }
    alg_.reset(alg);

    ULONG object_size = 0;
    ULONG written = 0;
    if (::BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH,
                            reinterpret_cast<PUCHAR>(&object_size), sizeof(object_size),
                            &written, 0) < 0) {
      return;
    }
    object_.resize(object_size);

    BCRYPT_HASH_HANDLE hash = nullptr;
    if (::BCryptCreateHash(alg, &hash, object_.data(), object_size, nullptr, 0, 0) < 0) {
      return;
    }
    hash_.reset(hash);
    ready_ = true;
  }

  bool ready() const { return ready_; }

  bool update(const void* data, std::size_t size) {
    if (!ready_) return false;
    ULONG consumed = 0;
    while (consumed < size) {
      const ULONG chunk = static_cast<ULONG>(
          std::min<std::size_t>(size - consumed, 1u << 20));
      auto* bytes = const_cast<PUCHAR>(static_cast<const unsigned char*>(data) + consumed);
      if (::BCryptHashData(hash_.get(), bytes, chunk, 0) < 0) {
        return false;
      }
      consumed += chunk;
    }
    return true;
  }

  std::string finish() {
    if (!ready_) return {};
    std::vector<unsigned char> digest(32);
    if (::BCryptFinishHash(hash_.get(), digest.data(), static_cast<ULONG>(digest.size()),
                           0) < 0) {
      return {};
    }
    return to_hex(digest);
  }

 private:
  UniqueAlg alg_;
  UniqueHash hash_;
  std::vector<unsigned char> object_;
  bool ready_ = false;
};

}  // namespace

std::string sha256_hex(const void* data, std::size_t size) {
  Hasher hasher;
  if (!hasher.ready()) return {};
  if (size > 0 && !hasher.update(data, size)) return {};
  return hasher.finish();
}

std::string sha256_hex(const std::string& bytes) {
  return sha256_hex(bytes.data(), bytes.size());
}

std::string sha256_file(const std::filesystem::path& path) {
  std::FILE* file = nullptr;
  if (::_wfopen_s(&file, path.wstring().c_str(), L"rb") != 0 || file == nullptr) {
    return {};
  }
  Hasher hasher;
  if (!hasher.ready()) {
    std::fclose(file);
    return {};
  }

  std::array<unsigned char, 1 << 16> buffer{};
  bool ok = true;
  for (;;) {
    const std::size_t read = std::fread(buffer.data(), 1, buffer.size(), file);
    if (read == 0) break;
    if (!hasher.update(buffer.data(), read)) {
      ok = false;
      break;
    }
  }
  std::fclose(file);
  if (!ok) return {};
  return hasher.finish();
}

}  // namespace vmb::hash
