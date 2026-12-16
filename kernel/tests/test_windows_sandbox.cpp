// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "backends/common.hpp"
#include "backends/windows_sandbox.hpp"
#include "core/backends.hpp"
#include "core/paths.hpp"
#include "util/error.hpp"
#include "util/text.hpp"

using namespace vmb;

namespace {

class EnvVar {
 public:
  EnvVar(const wchar_t* name, const std::wstring& value) : name_(name) {
    wchar_t buffer[4096] = {};
    const DWORD length = ::GetEnvironmentVariableW(name, buffer, 4096);
    if (length > 0 && length < 4096) {
      had_ = true;
      old_.assign(buffer, length);
    }
    ::SetEnvironmentVariableW(name, value.c_str());
  }
  ~EnvVar() {
    ::SetEnvironmentVariableW(name_.c_str(), had_ ? old_.c_str() : nullptr);
  }
  EnvVar(const EnvVar&) = delete;
  EnvVar& operator=(const EnvVar&) = delete;

 private:
  std::wstring name_;
  std::wstring old_;
  bool had_ = false;
};

struct SandboxFixture {
  std::filesystem::path dir;
  Paths paths;
  std::unique_ptr<Backend> backend;
  BackendEnv env;
  std::filesystem::path fake_exe;

  SandboxFixture() {
    dir = std::filesystem::temp_directory_path() /
          ("vmbridge-winsandbox-" + text::new_id(8));
    std::filesystem::create_directories(dir);
    paths = Paths::resolve(path_to_utf8(dir));
    paths.ensure_directories();
    fake_exe = dir / "WindowsSandbox.exe";
    {
      std::ofstream out(fake_exe, std::ios::binary);
      out << "not a real executable";
    }
    env.paths = &paths;
    env.store = nullptr;
    backend = make_windows_sandbox_backend();
    backend->bind(env);
  }
  ~SandboxFixture() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

VmSpec sandbox_spec(const std::string& name) {
  VmSpec spec;
  spec.name = name;
  spec.disposition = "sandbox";
  spec.cpu = 2;
  spec.mem_mb = 4096;
  spec.disk_gb = 40;
  spec.net = "nat";
  return spec;
}

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::string content;
  if (in) {
    in.seekg(0, std::ios::end);
    content.resize(static_cast<std::size_t>(in.tellg()));
    in.seekg(0, std::ios::beg);
    in.read(content.data(), static_cast<std::streamsize>(content.size()));
  }
  return content;
}

}  // namespace

TEST_CASE("windows sandbox: wsb builder emits options and XML-escapes paths") {
  winsandbox::Config config;
  config.name = "demo";
  config.networking = false;
  config.vgpu = true;
  config.memory_mb = 4096;
  config.mapped_folders.push_back(
      winsandbox::MappedFolder{"C:\\Tools & <x>", winsandbox::kGuestSharedFolder, true});
  config.logon_command = "cmd.exe /c \"C:\\a&b\\start.cmd\"";

  const std::string xml = winsandbox::build_wsb(config);
  CHECK(xml.find("<Configuration>") != std::string::npos);
  CHECK(xml.find("</Configuration>") != std::string::npos);
  CHECK(xml.find("<VGpu>Enable</VGpu>") != std::string::npos);
  CHECK(xml.find("<Networking>Disable</Networking>") != std::string::npos);
  CHECK(xml.find("<MemoryInMB>4096</MemoryInMB>") != std::string::npos);
  CHECK(xml.find("<HostFolder>C:\\Tools &amp; &lt;x&gt;</HostFolder>") !=
        std::string::npos);
  CHECK(xml.find("<SandboxFolder>C:\\Users\\WDAGUtilityAccount\\Desktop\\vm-bridge"
                 "</SandboxFolder>") != std::string::npos);
  CHECK(xml.find("<ReadOnly>true</ReadOnly>") != std::string::npos);
  CHECK(xml.find("<Command>cmd.exe /c &quot;C:\\a&amp;b\\start.cmd&quot;</Command>") !=
        std::string::npos);
}

TEST_CASE("windows sandbox: memory 0 omits MemoryInMB and no mappings means no element") {
  winsandbox::Config config;
  config.memory_mb = 0;
  config.networking = true;
  const std::string xml = winsandbox::build_wsb(config);
  CHECK(xml.find("MemoryInMB") == std::string::npos);
  CHECK(xml.find("<Networking>Enable</Networking>") != std::string::npos);
  CHECK(xml.find("MappedFolders") == std::string::npos);
  CHECK(xml.find("LogonCommand") == std::string::npos);
}

TEST_CASE("windows sandbox: xml_escape covers the five XML entities") {
  CHECK(winsandbox::xml_escape("a&b<c>d\"e'f") == "a&amp;b&lt;c&gt;d&quot;e&apos;f");
}

TEST_CASE("windows sandbox: backend declares honest capabilities") {
  SandboxFixture fixture;
  CHECK(fixture.backend->id() == "windows-sandbox");
  CHECK(fixture.backend->implemented());
  const Capabilities caps = fixture.backend->capabilities();
  CHECK(caps.create);
  CHECK(caps.configure);
  CHECK_FALSE(caps.snapshot);
  CHECK_FALSE(caps.remote_connect);
  CHECK(caps.screenshot == ScreenshotLevel::None);
  CHECK(caps.input == InputLevel::None);
  CHECK(caps.sandbox_disks);
  CHECK(caps.preset_style == "mapped-dir");
  CHECK(fixture.backend->required_privilege("create") == PrivilegeLevel::Admin);
}

TEST_CASE("windows sandbox: create generates a .wsb with read-only mappings") {
  SandboxFixture fixture;
  EnvVar exe(L"VMBRIDGE_SANDBOX_EXE", fixture.fake_exe.wstring());

  std::string reason;
  CHECK(fixture.backend->available(&reason));

  VmSpec spec = sandbox_spec("demo, & <vm>");
  spec.net = "none";
  spec.extra["vgpu"] = true;
  const std::string ref = fixture.backend->create(fixture.env, spec);
  CHECK_FALSE(ref.empty());

  const auto dir = fixture.paths.images_dir / "windows-sandbox" / ref;
  const std::string record = read_file(dir / "vm.json");
  const std::string wsb = read_file(dir / "sandbox.wsb");
  const std::string script = read_file(dir / "shared" / "start.cmd");

  CHECK(record.find("\"state\": \"off\"") != std::string::npos);
  CHECK(record.find("sandbox.wsb") != std::string::npos);
  CHECK(wsb.find("<Networking>Disable</Networking>") != std::string::npos);
  CHECK(wsb.find("<VGpu>Enable</VGpu>") != std::string::npos);
  CHECK(wsb.find("<MemoryInMB>4096</MemoryInMB>") != std::string::npos);
  CHECK(wsb.find("<ReadOnly>true</ReadOnly>") != std::string::npos);
  CHECK(wsb.find("shared</HostFolder>") != std::string::npos);
  CHECK(wsb.find("<LogonCommand>") != std::string::npos);
  CHECK(wsb.find("start.cmd") != std::string::npos);
  CHECK(script.find("@echo off") != std::string::npos);
  CHECK(script.find("cmd /k") != std::string::npos);

  CHECK(fixture.backend->state(fixture.env, ref).state == "off");
}

TEST_CASE("windows sandbox: persistent VMs and ISO images are refused honestly") {
  SandboxFixture fixture;
  EnvVar exe(L"VMBRIDGE_SANDBOX_EXE", fixture.fake_exe.wstring());

  VmSpec persistent = sandbox_spec("persistent");
  persistent.disposition = "persistent";
  try {
    fixture.backend->create(fixture.env, persistent);
    FAIL("expected SANDBOX_ONLY");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::SandboxOnly);
  }

  VmSpec with_iso = sandbox_spec("with-iso");
  with_iso.iso = "C:\\missing\\image.iso";
  try {
    fixture.backend->create(fixture.env, with_iso);
    FAIL("expected BACKEND_UNSUPPORTED");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::BackendUnsupported);
  }
}

TEST_CASE("windows sandbox: configure updates the wsb, unsupported options are refused") {
  SandboxFixture fixture;
  EnvVar exe(L"VMBRIDGE_SANDBOX_EXE", fixture.fake_exe.wstring());
  const std::string ref = fixture.backend->create(fixture.env, sandbox_spec("demo"));
  const auto wsb_path =
      fixture.paths.images_dir / "windows-sandbox" / ref / "sandbox.wsb";

  fixture.backend->configure(fixture.env, ref,
                             Json{{"name", "renamed"}, {"mem_mb", 6144}});
  const std::string updated = read_file(wsb_path);
  CHECK(updated.find("<MemoryInMB>6144</MemoryInMB>") != std::string::npos);

  try {
    fixture.backend->configure(fixture.env, ref, Json{{"cpu", 4}});
    FAIL("expected BACKEND_UNSUPPORTED");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::BackendUnsupported);
  }
}

TEST_CASE("windows sandbox: preset child disk is a descriptor and maps the preset folder") {
  SandboxFixture fixture;
  EnvVar exe(L"VMBRIDGE_SANDBOX_EXE", fixture.fake_exe.wstring());

  const auto preset_folder = fixture.dir / "presets";
  std::filesystem::create_directories(preset_folder);
  const auto preset_file = preset_folder / "tools_base.qcow2";
  {
    std::ofstream out(preset_file, std::ios::binary);
    out << "preset image bytes";
  }
  const auto child = fixture.dir / "vms" / "vm-1" / "disk.qcow2";
  std::filesystem::create_directories(child.parent_path());

  const std::string created = fixture.backend->create_child_disk(
      fixture.env, path_to_utf8(preset_file), path_to_utf8(child));
  CHECK(created == path_to_utf8(child));
  CHECK(std::filesystem::exists(child));
  CHECK(read_file(child).find("winsandbox-preset-mapping") != std::string::npos);

  VmSpec spec = sandbox_spec("preset-vm");
  spec.preset_id = "tools:base";
  spec.extra["disk_path"] = path_to_utf8(child);
  const std::string ref = fixture.backend->create(fixture.env, spec);
  const std::string wsb =
      read_file(fixture.paths.images_dir / "windows-sandbox" / ref / "sandbox.wsb");
  CHECK(wsb.find("tools_base.qcow2") == std::string::npos);  // filename is not mapped
  CHECK(wsb.find("presets</HostFolder>") != std::string::npos);
  CHECK(wsb.find(winsandbox::kGuestPresetFolder) != std::string::npos);
}

TEST_CASE("windows sandbox: destroy removes the VM directory") {
  SandboxFixture fixture;
  EnvVar exe(L"VMBRIDGE_SANDBOX_EXE", fixture.fake_exe.wstring());
  const std::string ref = fixture.backend->create(fixture.env, sandbox_spec("demo"));
  const auto dir = fixture.paths.images_dir / "windows-sandbox" / ref;
  CHECK(std::filesystem::exists(dir));
  fixture.backend->destroy(fixture.env, ref);
  CHECK_FALSE(std::filesystem::exists(dir));
  CHECK_THROWS_AS(fixture.backend->state(fixture.env, ref), Error);
}

TEST_CASE("windows sandbox: unsupported operations report BACKEND_UNSUPPORTED") {
  SandboxFixture fixture;
  try {
    fixture.backend->screenshot(fixture.env, "x");
    FAIL("expected BACKEND_UNSUPPORTED");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::BackendUnsupported);
  }
  try {
    fixture.backend->send_input(fixture.env, "x", InputEvent{});
    FAIL("expected BACKEND_UNSUPPORTED");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::BackendUnsupported);
  }
  try {
    fixture.backend->connect_info(fixture.env, "x");
    FAIL("expected BACKEND_UNSUPPORTED");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::BackendUnsupported);
  }
  try {
    fixture.backend->snapshot_list(fixture.env, "x");
    FAIL("expected NOT_IMPLEMENTED");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::NotImplemented);
    CHECK(error.extra()["capability"] == "snapshot");
  }
}
