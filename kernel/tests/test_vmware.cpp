// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "backends/common.hpp"
#include "backends/vmware.hpp"
#include "core/store.hpp"
#include "rfb/frame.hpp"
#include "util/text.hpp"

using namespace vmb;

// Pure Hyper-V WMI helpers implemented in backends/hyperv.cpp; exercised here
// without vmms, Hyper-V, or any elevation.
namespace vmb::hyperv {
std::optional<std::vector<std::uint8_t>> base64_decode(std::string_view text);
rfb::ScreenFrame rgb565_to_bgra(const std::uint8_t* data, std::size_t size, int width,
                                int height);
std::optional<std::uint32_t> virtual_key_for_name(const std::string& raw);
bool is_modifier_key(std::uint32_t virtual_key);
std::string join_remote_path(std::string base, const std::string& child);
std::string screenshot_script(const std::string& hyperv_name);
std::string key_script(const std::string& hyperv_name, std::uint32_t virtual_key);
std::string combo_script(const std::string& hyperv_name,
                         const std::vector<std::uint32_t>& keys);
struct TextOperation {
  enum class Kind { Text, Key };
  Kind kind = Kind::Text;
  std::string text;
  std::uint32_t virtual_key = 0;
};
std::string text_batch_script(const std::string& hyperv_name,
                              const std::vector<TextOperation>& operations);
std::string move_script(const std::string& hyperv_name, int x, int y);
std::string click_script(const std::string& hyperv_name, int x, int y, int button_index,
                         bool double_click);
std::string wheel_script(const std::string& hyperv_name, int x, int y, int delta);
}  // namespace vmb::hyperv

namespace {

std::size_t count_substrings(const std::string& haystack, const std::string& needle) {
  std::size_t count = 0;
  for (std::size_t offset = haystack.find(needle); offset != std::string::npos;
       offset = haystack.find(needle, offset + needle.size())) {
    ++count;
  }
  return count;
}

}  // namespace

TEST_CASE("vmware: vmx builder emits disk, CPU, memory and loopback VNC") {
  vmware::VmxConfig config;
  config.name = "demo \"vm\"";
  config.guest_os = "windows11-64";
  config.cpu = 4;
  config.mem_mb = 4096;
  config.disk_path = "C:\\vms\\demo\\disk.vmdk";
  config.iso_path = "C:\\iso\\setup.iso";
  config.net = "nat";
  config.vnc_port = 5907;
  config.vhv = true;

  const std::string vmx = vmware::build_vmx(config);
  CHECK(vmx.find("displayName = \"demo \\\"vm\\\"\"") != std::string::npos);
  CHECK(vmx.find("guestOS = \"windows11-64\"") != std::string::npos);
  CHECK(vmx.find("memsize = \"4096\"") != std::string::npos);
  CHECK(vmx.find("numvcpus = \"4\"") != std::string::npos);
  CHECK(vmx.find("scsi0:0.fileName = \"C:\\vms\\demo\\disk.vmdk\"") != std::string::npos);
  CHECK(vmx.find("ide1:0.fileName = \"C:\\iso\\setup.iso\"") != std::string::npos);
  CHECK(vmx.find("ethernet0.connectionType = \"nat\"") != std::string::npos);
  CHECK(vmx.find("RemoteDisplay.vnc.enabled = \"TRUE\"") != std::string::npos);
  CHECK(vmx.find("RemoteDisplay.vnc.port = \"5907\"") != std::string::npos);
  CHECK(vmx.find("RemoteDisplay.vnc.ip = \"127.0.0.1\"") != std::string::npos);
  CHECK(vmx.find("vhv.enable = \"TRUE\"") != std::string::npos);
}

TEST_CASE("vmware: vmx builder disables networking and CD-ROM when asked") {
  vmware::VmxConfig config;
  config.name = "minimal";
  config.disk_path = "disk.vmdk";
  config.net = "none";
  config.vnc_port = 5900;
  const std::string vmx = vmware::build_vmx(config);
  CHECK(vmx.find("ethernet0.present = \"FALSE\"") != std::string::npos);
  CHECK(vmx.find("ethernet0.connectionType") == std::string::npos);
  CHECK(vmx.find("ide1:0.present = \"FALSE\"") != std::string::npos);
  CHECK(vmx.find("RemoteDisplay.vnc.port = \"5900\"") != std::string::npos);
  CHECK(vmx.find("vhv.enable") == std::string::npos);
}

TEST_CASE("vmware: backend declares VM lifecycle and VNC capabilities") {
  const auto backend = make_vmware_backend();
  CHECK(backend->id() == "vmware");
  CHECK(backend->implemented());
  const Capabilities caps = backend->capabilities();
  CHECK(caps.create);
  CHECK(caps.configure);
  CHECK(caps.snapshot);
  CHECK(caps.sandbox_disks);
  CHECK(caps.remote_connect);
  CHECK(caps.screenshot == ScreenshotLevel::Full);
  CHECK(caps.input == InputLevel::Full);
  CHECK(caps.preset_style == "copied-disk");
  CHECK(backend->export_format() == "vmdk");
  CHECK(backend->supports_preset_export());
  CHECK(backend->required_privilege("create") == PrivilegeLevel::None);
}

// Defined in backends/virtualbox.cpp (no public header): the extension-pack
// parser is pure, so it can be tested without VirtualBox installed.
namespace vmb::vbox {
bool has_vnc_extpack(const std::string& output);
}

TEST_CASE("virtualbox: VNC extension-pack detection parses VBoxManage list extpacks output") {
  // Shape of `VBoxManage list extpacks` for an installed, usable VNC pack.
  CHECK(vbox::has_vnc_extpack(
      "Extension Packs: 1\n"
      "Pack no. 0:   VNC\n"
      "Version:      7.2.24\n"
      "Revision:     175303\n"
      "Edition:      GPL\n"
      "Description:  VirtualBox VNC VRDE module\n"
      "VRDE Module:  VNC\n"
      "Usable:       true\n"
      "Why unusable:\n"));
  CHECK(vbox::has_vnc_extpack("Pack no. 0: VNC Extension Pack\nUsable: true\n"));
  CHECK(vbox::has_vnc_extpack("Name: VNC\nUsable: true\n"));
  CHECK(vbox::has_vnc_extpack("pack no. 0: vnc\n"));  // case-insensitive
  CHECK(vbox::has_vnc_extpack("Pack no. 0: Some Pack\nName: VNC\nUsable: true\n"));
}

TEST_CASE("virtualbox: VNC extension-pack detection rejects missing, unusable and unrelated packs") {
  CHECK_FALSE(vbox::has_vnc_extpack(""));
  CHECK_FALSE(vbox::has_vnc_extpack("Extension Packs: 0\n"));
  // The standard Oracle extension pack ships VRDP, not the VNC VRDE module.
  CHECK_FALSE(vbox::has_vnc_extpack(
      "Extension Packs: 1\n"
      "Pack no. 0:   Oracle VirtualBox Extension Pack\n"
      "Description:  Oracle Cloud Infrastructure Integration, Host Webcam, "
      "VirtualBox RDP, PXE ROM\n"
      "VRDE Module:  VBoxVRDP\n"
      "Usable:       true\n"));
  // A VNC mention in a free-text description must not enable the VNC path.
  CHECK_FALSE(vbox::has_vnc_extpack(
      "Pack no. 0: Oracle VirtualBox Extension Pack\n"
      "Description:  adds VNC-like remote display support\n"
      "VRDE Module:  VBoxVRDP\n"
      "Usable:       true\n"));
  // An installed but unusable VNC pack cannot back a VRDE VNC console.
  CHECK_FALSE(vbox::has_vnc_extpack("Pack no. 0: VNC\nUsable: false\n"));
  // Only one of several packs needs to be the usable VNC pack.
  CHECK(vbox::has_vnc_extpack(
      "Extension Packs: 2\n"
      "Pack no. 0: Oracle VirtualBox Extension Pack\nVRDE Module: VBoxVRDP\nUsable: true\n"
      "Pack no. 1: VNC\nVRDE Module: VNC\nUsable: true\n"));
}

TEST_CASE("hyperv: backend advertises native WMI screenshot and full input") {
  const auto backend = make_hyperv_backend();
  CHECK(backend->id() == "hyperv");
  CHECK(backend->implemented());
  const Capabilities caps = backend->capabilities();
  CHECK(caps.create);
  CHECK(caps.configure);
  CHECK(caps.snapshot);
  CHECK(caps.sandbox_disks);
  CHECK(caps.remote_connect);
  CHECK(caps.screenshot == ScreenshotLevel::Full);
  CHECK(caps.input == InputLevel::Full);
  CHECK(caps.preset_style == "vhdx-parent");
  CHECK(backend->export_format() == "vhdx");
  CHECK(backend->supports_screen());
  CHECK(backend->supports_preset_export());
  CHECK(caps.extra.contains("note"));
  CHECK(caps.extra["note"].get<std::string>().find("WMI") != std::string::npos);
}

TEST_CASE("hyperv: base64 decoder handles padding, whitespace and invalid input") {
  const auto empty = hyperv::base64_decode("");
  REQUIRE(empty.has_value());
  CHECK(empty->empty());

  const auto bytes = hyperv::base64_decode("AAEC/w==");
  REQUIRE(bytes.has_value());
  REQUIRE(bytes->size() == 4);
  CHECK((*bytes)[0] == 0x00);
  CHECK((*bytes)[1] == 0x01);
  CHECK((*bytes)[2] == 0x02);
  CHECK((*bytes)[3] == 0xFF);

  // Line-wrapped output from PowerShell serializers is accepted.
  const auto wrapped = hyperv::base64_decode("SGVs\r\nbG8=");
  REQUIRE(wrapped.has_value());
  CHECK(std::string(wrapped->begin(), wrapped->end()) == "Hello");

  CHECK_FALSE(hyperv::base64_decode("SGVsbG8").has_value());      // missing padding
  CHECK_FALSE(hyperv::base64_decode("SGVs!G8=").has_value());     // invalid character
  CHECK_FALSE(hyperv::base64_decode("AB==").has_value());         // non-canonical tail bits
  CHECK_FALSE(hyperv::base64_decode("SG==SG==").has_value());     // padding in the middle
  CHECK_FALSE(hyperv::base64_decode("A===").has_value());         // too much padding
}

TEST_CASE("hyperv: RGB565 little-endian pixels convert to BGRA") {
  // Red 0xF800, green 0x07E0, blue 0x001F, then a mixed 0x1234 pixel.
  const std::uint8_t pixels[] = {0x00, 0xF8, 0xE0, 0x07, 0x1F,
                                 0x00, 0x34, 0x12};
  const rfb::ScreenFrame frame =
      hyperv::rgb565_to_bgra(pixels, sizeof(pixels), 4, 1);
  REQUIRE(frame.valid());
  CHECK(frame.width == 4);
  CHECK(frame.height == 1);
  REQUIRE(frame.pixels.size() == 16);
  // BGRA order, all channels expanded to full range, alpha opaque.
  CHECK(frame.pixels[0] == 0);
  CHECK(frame.pixels[1] == 0);
  CHECK(frame.pixels[2] == 255);
  CHECK(frame.pixels[3] == 255);
  CHECK(frame.pixels[4] == 0);
  CHECK(frame.pixels[5] == 255);
  CHECK(frame.pixels[6] == 0);
  CHECK(frame.pixels[7] == 255);
  CHECK(frame.pixels[8] == 255);
  CHECK(frame.pixels[9] == 0);
  CHECK(frame.pixels[10] == 0);
  CHECK(frame.pixels[11] == 255);
  CHECK(frame.pixels[12] == 0xA5);  // b5 = 20 -> (20 << 3) | (20 >> 2) = 165
  CHECK(frame.pixels[13] == 0x45);  // g6 = 17 -> (17 << 2) | (17 >> 4) = 69
  CHECK(frame.pixels[14] == 0x10);  // r5 = 2  -> (2 << 3) | (2 >> 2) = 16
  CHECK(frame.pixels[15] == 255);
}

TEST_CASE("hyperv: RGB565 conversion tolerates the extra WMI bytes and rejects truncation") {
  // Two pixels followed by the four extra bytes reported by Hyper-V WMI.
  const std::uint8_t with_extra[] = {0x00, 0xF8, 0x1F, 0x00,
                                     0xDE, 0xAD, 0xBE, 0xEF};
  const rfb::ScreenFrame frame =
      hyperv::rgb565_to_bgra(with_extra, sizeof(with_extra), 2, 1);
  REQUIRE(frame.valid());
  CHECK(frame.pixels.size() == 8);
  CHECK(frame.pixels[0] == 0);
  CHECK(frame.pixels[2] == 255);  // first pixel red
  CHECK(frame.pixels[4] == 255);  // second pixel blue
  CHECK(frame.pixels[6] == 0);

  const std::uint8_t truncated[] = {0x00, 0xF8, 0x1F};
  CHECK_THROWS_AS(hyperv::rgb565_to_bgra(truncated, sizeof(truncated), 2, 1), Error);
  CHECK_THROWS_AS(hyperv::rgb565_to_bgra(nullptr, 0, 1, 1), Error);
  CHECK_THROWS_AS(hyperv::rgb565_to_bgra(truncated, sizeof(truncated), 0, 1), Error);
}

TEST_CASE("hyperv: rfb key names map to Windows virtual-key codes") {
  struct KeyCase {
    const char* name;
    std::uint32_t code;
  };
  const KeyCase cases[] = {
      {"enter", 0x0D},   {"return", 0x0D},  {"tab", 0x09},    {"esc", 0x1B},
      {"escape", 0x1B},  {"backspace", 0x08}, {"delete", 0x2E}, {"del", 0x2E},
      {"insert", 0x2D},  {"ins", 0x2D},    {"space", 0x20},  {"home", 0x24},
      {"end", 0x23},     {"left", 0x25},   {"up", 0x26},     {"right", 0x27},
      {"down", 0x28},    {"pageup", 0x21}, {"pgup", 0x21},   {"pagedown", 0x22},
      {"pgdn", 0x22},    {"ctrl", 0x11},   {"control", 0x11}, {"alt", 0x12},
      {"shift", 0x10},   {"win", 0x5B},    {"meta", 0x5B},   {"super", 0x5B},
      {"f1", 0x70},      {"F12", 0x7B},    {"a", 0x41},      {"Z", 0x5A},
      {"5", 0x35},       {"  F5  ", 0x74},
  };
  for (const auto& item : cases) {
    const auto code = hyperv::virtual_key_for_name(item.name);
    REQUIRE(code.has_value());
    CHECK(*code == item.code);
  }
  CHECK_FALSE(hyperv::virtual_key_for_name("").has_value());
  CHECK_FALSE(hyperv::virtual_key_for_name("nope").has_value());
  CHECK_FALSE(hyperv::virtual_key_for_name("!").has_value());
  CHECK_FALSE(hyperv::virtual_key_for_name("f13").has_value());
  CHECK(hyperv::is_modifier_key(0x10));
  CHECK(hyperv::is_modifier_key(0x11));
  CHECK(hyperv::is_modifier_key(0x12));
  CHECK(hyperv::is_modifier_key(0x5B));
  CHECK_FALSE(hyperv::is_modifier_key(0x0D));
}

TEST_CASE("hyperv: remote VM paths join on the remote host") {
  CHECK(hyperv::join_remote_path("C:\\ProgramData\\vmbridge\\images\\hyperv", "abc123") ==
        "C:\\ProgramData\\vmbridge\\images\\hyperv\\abc123");
  CHECK(hyperv::join_remote_path("C:\\ProgramData\\vmbridge\\images\\hyperv\\", "abc123") ==
        "C:\\ProgramData\\vmbridge\\images\\hyperv\\abc123");
  CHECK(hyperv::join_remote_path("C:\\", "abc123") == "C:\\abc123");
  CHECK(hyperv::join_remote_path("C:/vms/", "disk.vhdx") == "C:/vms\\disk.vhdx");
  CHECK(hyperv::join_remote_path("", "abc123") == ".\\abc123");
  CHECK(hyperv::join_remote_path("\\\\server\\share\\vms\\", "abc123") ==
        "\\\\server\\share\\vms\\abc123");
}

TEST_CASE("hyperv: remote endpoint disables local presets in capabilities") {
  struct TempDir {
    std::filesystem::path path;
    TempDir()
        : path(std::filesystem::temp_directory_path() /
               ("vmbridge-hv-cap-" + text::new_id(10))) {
      std::filesystem::create_directories(path);
    }
    ~TempDir() {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  };
  TempDir temp;
  Store store(temp.path / "state.db");
  store.meta_set("hyperv.endpoint", "hyperv-node.example");
  BackendEnv env;
  env.store = &store;
  const auto backend = make_hyperv_backend();
  backend->bind(env);

  CHECK(backend->available(nullptr));
  const Capabilities caps = backend->capabilities();
  CHECK(caps.screenshot == ScreenshotLevel::Full);
  CHECK(caps.input == InputLevel::Full);
  CHECK_FALSE(caps.sandbox_disks);
  CHECK(caps.preset_style == "none");
  CHECK(backend->supports_screen());
  CHECK_FALSE(backend->supports_preset_export());

  VmSpec spec;
  spec.name = "remote-preset";
  spec.extra["disk_path"] = "C:\\local\\preset-child.vhdx";
  try {
    backend->create(env, spec);
    FAIL("expected BACKEND_UNSUPPORTED for a local preset disk on a remote endpoint");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::BackendUnsupported);
  }
  try {
    backend->create_child_disk(env, "C:\\local\\parent.vhdx", "C:\\local\\child.vhdx");
    FAIL("expected BACKEND_UNSUPPORTED for a local child disk on a remote endpoint");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::BackendUnsupported);
  }
  try {
    backend->export_disk(env, "missing", "C:\\local\\export.vhdx");
    FAIL("expected BACKEND_UNSUPPORTED for a local export on a remote endpoint");
  } catch (const Error& error) {
    CHECK(error.code() == ErrorCode::BackendUnsupported);
  }
}

TEST_CASE("hyperv: screenshot script uses realized settings, video head and thumbnail WMI") {
  const std::string name = "vmbridge-test01";
  const std::string script = hyperv::screenshot_script(name);
  CHECK(script.find("Get-CimInstance -Namespace $ns -ClassName Msvm_ComputerSystem") !=
        std::string::npos);
  CHECK(script.find("vmbridge-test01") != std::string::npos);
  CHECK(script.find("Msvm_VirtualSystemSettingData") != std::string::npos);
  CHECK(script.find("Microsoft:Hyper-V:System:Realized") != std::string::npos);
  CHECK(script.find("Msvm_SyntheticDisplayController") != std::string::npos);
  CHECK(script.find("Msvm_VideoHead") != std::string::npos);
  CHECK(script.find("CurrentHorizontalResolution") != std::string::npos);
  CHECK(script.find("CurrentVerticalResolution") != std::string::npos);
  CHECK(script.find("GetVirtualSystemThumbnailImage") != std::string::npos);
  CHECK(script.find("TargetSystem = [CimInstance]$sd") != std::string::npos);
  CHECK(script.find("WidthPixels = [uint16]$w") != std::string::npos);
  CHECK(script.find("HeightPixels = [uint16]$h") != std::string::npos);
  CHECK(script.find("keyCode = [uint32]0x10") != std::string::npos);
  CHECK(script.find("Start-Sleep -Milliseconds 1500") != std::string::npos);
  CHECK(script.find("[Convert]::ToBase64String($bytes, 0, $byteCount)") !=
        std::string::npos);
}

TEST_CASE("hyperv: input scripts emit the documented WMI methods and parameters") {
  const std::string name = "vmbridge-test01";

  const std::string key = hyperv::key_script(name, 0x0D);
  CHECK(key.find("Msvm_Keyboard") != std::string::npos);
  CHECK(key.find("MethodName TypeKey") != std::string::npos);
  CHECK(key.find("keyCode = [uint32]0x0D") != std::string::npos);
  CHECK(key.find("ReturnValue") != std::string::npos);

  const std::string combo = hyperv::combo_script(name, {0x11, 0x12, 0x2E});
  CHECK(combo.find("$keys = @(0x11, 0x12, 0x2E)") != std::string::npos);
  CHECK(combo.find("MethodName PressKey") != std::string::npos);
  CHECK(combo.find("MethodName ReleaseKey") != std::string::npos);
  CHECK(combo.find("Start-Sleep -Milliseconds 30") != std::string::npos);
  CHECK(combo.find("finally") != std::string::npos);

  hyperv::TextOperation text_operation;
  text_operation.kind = hyperv::TextOperation::Kind::Text;
  text_operation.text = "Hello 'world'";
  hyperv::TextOperation enter_operation;
  enter_operation.kind = hyperv::TextOperation::Kind::Key;
  enter_operation.virtual_key = 0x0D;
  const std::string text =
      hyperv::text_batch_script(name, {text_operation, enter_operation});
  CHECK(text.find("Msvm_Keyboard") != std::string::npos);
  CHECK(text.find("MethodName TypeText") != std::string::npos);
  CHECK(text.find("asciiText = 'Hello ''world'''") != std::string::npos);
  CHECK(text.find("MethodName TypeKey") != std::string::npos);
  CHECK(text.find("keyCode = [uint32]0x0D") != std::string::npos);

  const std::string move = hyperv::move_script(name, 10, 20);
  CHECK(move.find("Msvm_SyntheticMouse") != std::string::npos);
  CHECK(move.find("MethodName SetAbsolutePosition") != std::string::npos);
  CHECK(move.find("horizontalPosition = [int32]10; verticalPosition = [int32]20") !=
        std::string::npos);
  CHECK(move.find("ClickButton") == std::string::npos);

  const std::string click = hyperv::click_script(name, 10, 20, 1, false);
  CHECK(click.find("horizontalPosition = [int32]10; verticalPosition = [int32]20") !=
        std::string::npos);
  CHECK(click.find("buttonIndex = [uint32]1") != std::string::npos);
  CHECK(count_substrings(click, "MethodName ClickButton") == 1);

  const std::string double_click = hyperv::click_script(name, 30, 40, 2, true);
  CHECK(double_click.find("horizontalPosition = [int32]30; verticalPosition = [int32]40") !=
        std::string::npos);
  CHECK(double_click.find("buttonIndex = [uint32]2") != std::string::npos);
  CHECK(count_substrings(double_click, "MethodName ClickButton") == 2);

  const std::string wheel = hyperv::wheel_script(name, 5, 6, -240);
  CHECK(wheel.find("horizontalPosition = [int32]5; verticalPosition = [int32]6") !=
        std::string::npos);
  CHECK(wheel.find("MethodName SetScrollPosition") != std::string::npos);
  CHECK(wheel.find("scrollPositionDelta = [int32]-240") != std::string::npos);
}
