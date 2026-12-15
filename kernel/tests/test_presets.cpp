// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "backends/common.hpp"
#include "core/backends.hpp"
#include "core/paths.hpp"
#include "core/presets.hpp"
#include "core/store.hpp"
#include "util/error.hpp"
#include "util/hash.hpp"
#include "util/text.hpp"

using namespace vmb;

namespace {

struct PresetFixture {
  std::filesystem::path dir;
  Paths paths;
  std::unique_ptr<Store> store;

  PresetFixture() {
    dir = std::filesystem::temp_directory_path() / ("vmbridge-preset-" + text::new_id(8));
    std::filesystem::create_directories(dir);
    paths = Paths::resolve(path_to_utf8(dir));
    paths.ensure_directories();
    store = std::make_unique<Store>(paths.state_db);
  }

  ~PresetFixture() {
    // Preset images are read-only; make them writable again before cleanup.
    std::error_code ec;
    const auto presets = preset_storage_dir(paths);
    if (std::filesystem::exists(presets, ec)) {
      for (const auto& entry : std::filesystem::recursive_directory_iterator(presets, ec)) {
        if (entry.is_regular_file(ec)) clear_read_only(entry.path());
      }
    }
    std::filesystem::remove_all(dir, ec);
  }

  // Creates a small source image outside the preset store.
  std::string make_source(const std::string& name, const std::string& content) {
    const auto source = dir / name;
    std::ofstream out(source, std::ios::binary | std::ios::trunc);
    out << content;
    out.close();
    return path_to_utf8(source);
  }

  PresetInput input(const std::string& id, const std::string& source) {
    PresetInput in;
    in.id = id;
    in.title = "Title " + id;
    in.summary = "one line summary";
    in.detail = "# details\ncontains tools and a login hint";
    in.os = "Windows";
    in.arch = "x64";
    in.format = "vhdx";
    in.version = "1.0";
    in.tags = {"dev", "browser"};
    in.backend_compat = {"hyperv", "qemu"};
    in.source_path = source;
    return in;
  }
};

std::int64_t now_seconds() {
  return *text::parse_instant(text::now_iso8601());
}

}  // namespace

TEST_CASE("hash: sha256 matches known vectors") {
  CHECK(hash::sha256_hex(std::string("")) ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(hash::sha256_hex(std::string("abc")) ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST_CASE("hash: file digest matches the memory digest") {
  PresetFixture fixture;
  const std::string source = fixture.make_source("image.bin", std::string(100000, 'x'));
  CHECK(hash::sha256_file(path_from_utf8(source)) ==
        hash::sha256_hex(std::string(100000, 'x')));
  CHECK(hash::sha256_file(path_from_utf8(source) / "missing").empty());
}

TEST_CASE("preset id parsing") {
  const auto ok = parse_preset_id("tools:win11-base");
  REQUIRE(ok.has_value());
  CHECK(ok->ns == "tools");
  CHECK(ok->name == "win11-base");

  CHECK_FALSE(parse_preset_id("tools").has_value());
  CHECK_FALSE(parse_preset_id(":name").has_value());
  CHECK_FALSE(parse_preset_id("ns:").has_value());
  CHECK_FALSE(parse_preset_id("bad ns:name").has_value());
  CHECK_FALSE(parse_preset_id("ns:na/me").has_value());
}

TEST_CASE("preset validation reports every missing field") {
  PresetInput empty;
  try {
    validate_preset_input(empty);
    FAIL("expected PRESET_REQUIRED_FIELDS");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::PresetRequiredFields);
    const Json& missing = error.extra()["missing"];
    REQUIRE(missing.is_array());
    CHECK(missing.size() == 5);  // id, title, summary, detail, source_path
  }
}

TEST_CASE("preset validation rejects a malformed id") {
  PresetFixture fixture;
  PresetInput in = fixture.input("no-namespace", fixture.make_source("a.bin", "abc"));
  try {
    validate_preset_input(in);
    FAIL("expected PRESET_REQUIRED_FIELDS");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::PresetRequiredFields);
    CHECK(error.extra()["field"] == "id");
  }
}

TEST_CASE("register imports the image, hashes it and marks it read-only") {
  PresetFixture fixture;
  const std::string source = fixture.make_source("base.vhdx", "fake disk content");
  const PresetRecord record =
      register_preset(*fixture.store, fixture.paths, fixture.input("tools:base", source));

  CHECK(record.id == "tools:base");
  CHECK(record.namespace_name == "tools");
  CHECK(record.name == "base");
  CHECK(record.sha256.size() == 64);
  CHECK(record.sha256 == hash::sha256_hex(std::string("fake disk content")));
  CHECK(record.size_bytes ==
        static_cast<std::int64_t>(std::string("fake disk content").size()));
  CHECK(record.format == "vhdx");
  CHECK(record.read_only);

  const auto stored = path_from_utf8(record.file_path);
  CHECK(std::filesystem::exists(stored));
  CHECK(stored.parent_path() == preset_storage_dir(fixture.paths));

  const DWORD attributes = ::GetFileAttributesW(stored.wstring().c_str());
  CHECK((attributes & FILE_ATTRIBUTE_READONLY) != 0);

  PresetRecord loaded;
  REQUIRE(fixture.store->preset_get("tools:base", &loaded));
  CHECK(loaded.sha256 == record.sha256);
}

TEST_CASE("register rejects a duplicate id") {
  PresetFixture fixture;
  const std::string source = fixture.make_source("base.vhdx", "content");
  (void)register_preset(*fixture.store, fixture.paths, fixture.input("tools:base", source));

  try {
    (void)register_preset(*fixture.store, fixture.paths, fixture.input("tools:base", source));
    FAIL("expected ALREADY_EXISTS");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::AlreadyExists);
  }
}

TEST_CASE("register rejects a missing source image") {
  PresetFixture fixture;
  PresetInput in = fixture.input("tools:missing", path_to_utf8(fixture.dir / "nope.vhdx"));
  try {
    (void)register_preset(*fixture.store, fixture.paths, in);
    FAIL("expected NOT_FOUND");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::NotFound);
  }
}

TEST_CASE("verification catches a wrong digest, wrong size and a missing file") {
  PresetFixture fixture;
  const std::string source = fixture.make_source("base.vhdx", "content");
  PresetRecord record =
      register_preset(*fixture.store, fixture.paths, fixture.input("tools:base", source));
  CHECK(verify_preset_file(record, nullptr));

  PresetRecord tampered = record;
  tampered.sha256 = std::string(64, 'a');
  std::string error;
  CHECK_FALSE(verify_preset_file(tampered, &error));
  CHECK(error.find("checksum") != std::string::npos);

  PresetRecord wrong_size = record;
  wrong_size.size_bytes = record.size_bytes + 10;
  CHECK_FALSE(verify_preset_file(wrong_size, &error));
  CHECK(error.find("size") != std::string::npos);

  PresetRecord missing = record;
  missing.file_path = path_to_utf8(fixture.dir / "gone.vhdx");
  CHECK_FALSE(verify_preset_file(missing, &error));
  CHECK(error.find("missing") != std::string::npos);
}

TEST_CASE("a modified image is detected by the digest") {
  PresetFixture fixture;
  const std::string source = fixture.make_source("base.vhdx", "content");
  PresetRecord record =
      register_preset(*fixture.store, fixture.paths, fixture.input("tools:base", source));

  // Simulate an out-of-band modification: make it writable, change a byte while
  // keeping the same size (so only the digest can catch it), then check that
  // verification refuses it.
  const auto stored = path_from_utf8(record.file_path);
  REQUIRE(clear_read_only(stored));
  {
    std::ofstream out(stored, std::ios::binary | std::ios::trunc);
    REQUIRE(out.good());
    out << "contenT";  // same 7 bytes as the original "content"
  }
  REQUIRE(std::filesystem::file_size(stored) ==
          static_cast<std::uintmax_t>(record.size_bytes));
  std::string error;
  CHECK_FALSE(verify_preset_file(record, &error));
  CHECK(error.find("checksum") != std::string::npos);
}

TEST_CASE("remove deletes the row and the image file") {
  PresetFixture fixture;
  const std::string source = fixture.make_source("base.vhdx", "content");
  const PresetRecord record =
      register_preset(*fixture.store, fixture.paths, fixture.input("tools:base", source));
  const auto stored = path_from_utf8(record.file_path);
  REQUIRE(std::filesystem::exists(stored));

  CHECK(remove_preset(*fixture.store, fixture.paths, "tools:base"));
  CHECK_FALSE(fixture.store->preset_exists("tools:base"));
  CHECK_FALSE(std::filesystem::exists(stored));
}

TEST_CASE("registered presets answer the documented filters") {
  PresetFixture fixture;

  PresetInput win = fixture.input("tools:win11",
                                  fixture.make_source("win.vhdx", std::string(2000, 'w')));
  win.os = "windows";
  win.arch = "x64";
  win.tags = {"dev", "browser"};
  win.backend_compat = {"hyperv", "qemu"};
  (void)register_preset(*fixture.store, fixture.paths, win);

  PresetInput linux = fixture.input("tools:ubuntu",
                                    fixture.make_source("lin.qcow2", std::string(500, 'l')));
  linux.os = "linux";
  linux.arch = "x64";
  linux.format = "qcow2";
  linux.tags = {"dev", "cli"};
  linux.backend_compat = {"qemu", "pve"};
  (void)register_preset(*fixture.store, fixture.paths, linux);

  PresetQuery q;
  q.ns = "tools";
  CHECK(fixture.store->preset_list(q).size() == 2);

  q = {};
  q.os = "linux";
  CHECK(fixture.store->preset_list(q).size() == 1);

  q = {};
  q.backend_compat = "hyperv";
  CHECK(fixture.store->preset_list(q).size() == 1);

  q = {};
  q.tag = "dev";
  CHECK(fixture.store->preset_list(q).size() == 2);

  q = {};
  q.min_size = 1000;
  CHECK(fixture.store->preset_list(q).size() == 1);

  q = {};
  q.text = "login hint";
  CHECK(fixture.store->preset_list(q).size() == 2);

  q = {};
  q.name_like = "ubuntu";
  const auto rows = fixture.store->preset_list(q);
  REQUIRE(rows.size() == 1);
  CHECK(rows[0].format == "qcow2");

  q = {};
  q.sort = "size_asc";
  const auto sorted = fixture.store->preset_list(q);
  REQUIRE(sorted.size() == 2);
  CHECK(sorted[0].size_bytes < sorted[1].size_bytes);
}

TEST_CASE("mock backend exports a disk image and clones it as a child") {
  PresetFixture fixture;
  Backend* backend = make_mock_backend().release();
  std::unique_ptr<Backend> owned(backend);
  BackendEnv env{&fixture.paths, fixture.store.get()};
  backend->bind(env);

  VmSpec spec;
  spec.name = "to-seal";
  const std::string ref = backend->create(env, spec);

  const auto export_path = fixture.dir / "exported.vhdx";
  backend->export_disk(env, ref, path_to_utf8(export_path));
  REQUIRE(std::filesystem::exists(export_path));
  CHECK(backend->supports_preset_export());

  const PresetRecord record =
      register_preset(*fixture.store, fixture.paths,
                      fixture.input("tools:sealed", path_to_utf8(export_path)));

  const auto child_path = fixture.dir / "child.vhdx";
  const std::string child =
      backend->create_child_disk(env, record.file_path, path_to_utf8(child_path));
  CHECK(child == path_to_utf8(child_path));
  REQUIRE(std::filesystem::exists(child_path));

  std::ifstream in(child_path);
  const std::string content((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
  CHECK(content.find("mock-differencing-disk") != std::string::npos);

  // Parse instead of substring matching: JSON escaping doubles the backslashes
  // in Windows paths.
  const Json child_json = Json::parse(content);
  CHECK(child_json["parent_sha256"] == record.sha256);
  CHECK(child_json["parent"] == record.file_path);
}

TEST_CASE("mock child creation refuses a missing parent") {
  PresetFixture fixture;
  Backend* backend = make_mock_backend().release();
  std::unique_ptr<Backend> owned(backend);
  BackendEnv env{&fixture.paths, fixture.store.get()};
  backend->bind(env);

  CHECK_THROWS_AS(
      backend->create_child_disk(env, path_to_utf8(fixture.dir / "nope.vhdx"),
                                 path_to_utf8(fixture.dir / "child.vhdx")),
      Error);
}

TEST_CASE("unimplemented backends report that preset export is not implemented yet") {
  PresetFixture fixture;
  const auto backends = create_backends();
  REQUIRE_FALSE(backends.empty());
  for (const auto& backend : backends) {
    // Implemented backends each ship their own export path; only the remaining
    // planned platform stubs must refuse with the milestone marker.
    if (backend->implemented()) continue;
    CHECK_FALSE(backend->supports_preset_export());
    BackendEnv env{&fixture.paths, fixture.store.get()};
    try {
      backend->export_disk(env, "ref", path_to_utf8(fixture.dir / "x.img"));
      FAIL("expected NOT_IMPLEMENTED");
    } catch (const Error& error) {
      CHECK(error.code() == ErrorCode::NotImplemented);
      CHECK(error.extra()["milestone"] == "M7");
    }
  }
  (void)now_seconds;
}
