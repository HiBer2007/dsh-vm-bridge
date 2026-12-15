// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// Test double for qemu-img.exe. It implements just enough of the CLI surface
// (create/info/resize/convert/--version) for the QEMU backend integration test
// to run on a host without QEMU installed.

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "util/text.hpp"

namespace {

std::wstring option_value(const std::vector<std::wstring>& args, const std::wstring& flag) {
  for (std::size_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i] == flag) return args[i + 1];
  }
  return {};
}

std::string read_text(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  std::vector<std::wstring> args;
  for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
  if (args.empty()) return 2;
  if (args[0] == L"--version") {
    std::cout << "qemu-img version 11.1.0-fake\n";
    return 0;
  }

  if (args[0] == L"create") {
    const std::wstring format = option_value(args, L"-f");
    const std::wstring backing = option_value(args, L"-b");
    std::wstring path;
    for (std::size_t i = 1; i < args.size(); ++i) {
      if (args[i] == L"-f" || args[i] == L"-F" || args[i] == L"-b") {
        ++i;
        continue;
      }
      path = args[i];
      break;
    }
    if (path.empty()) return 2;
    const std::filesystem::path target(path);
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (!out) return 1;
    out << "FAKE-QCOW2\n";
    out << "format=" << vmb::text::to_utf8(format.empty() ? L"qcow2" : format) << "\n";
    out << "parent=" << vmb::text::to_utf8(backing) << "\n";
    out << "rest=";
    for (std::size_t i = 1; i < args.size(); ++i) out << vmb::text::to_utf8(args[i]) << " ";
    out << "\n";
    std::cout << "Formatting '" << vmb::text::to_utf8(path) << "', fmt=qcow2\n";
    return 0;
  }

  if (args[0] == L"info") {
    const std::filesystem::path path = args.back();
    if (!std::filesystem::exists(path)) return 1;
    const std::string content = read_text(path);
    std::cout << "{\"format\":\"qcow2\",\"virtual-size\":1073741824";
    std::cout << "}\n";
    (void)content;
    return 0;
  }

  if (args[0] == L"resize") {
    if (args.size() < 3) return 2;
    const std::filesystem::path path = args[args.size() - 2];
    if (!std::filesystem::exists(path)) return 1;
    std::ofstream out(path, std::ios::binary | std::ios::app);
    out << "\nresized=" << vmb::text::to_utf8(args.back()) << "\n";
    std::cout << "Image resized.\n";
    return 0;
  }

  if (args[0] == L"convert") {
    if (args.size() < 3) return 2;
    const std::filesystem::path source = args[args.size() - 2];
    const std::filesystem::path target = args.back();
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    std::filesystem::copy_file(source, target,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) return 1;
    std::cout << "Converted.\n";
    return 0;
  }

  std::cerr << "fake qemu-img: unsupported command\n";
  return 2;
}
