// SPDX-License-Identifier: LicenseRef-OIHS-1.1
// Copyright (C) 2026 HiBer2007
//
// Hyper-V backend. The Hyper-V PowerShell module is the control plane: every
// operation is a short script that returns one JSON object. A configured
// hyperv.endpoint wraps the same script in Invoke-Command (PowerShell
// remoting), so local and remote hosts share one implementation.
//
// The native console path goes through Hyper-V WMI v2 (root\virtualization\v2):
// Msvm_VirtualSystemManagementService.GetVirtualSystemThumbnailImage returns
// RGB565 pixels, and Msvm_Keyboard / Msvm_SyntheticMouse inject input without a
// guest agent. vmconnect remains available through connect_info for humans.

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "backends/common.hpp"
#include "core/paths.hpp"
#include "core/store.hpp"
#include "rfb/frame.hpp"
#include "rfb/keysym.hpp"
#include "util/error.hpp"
#include "util/process.hpp"
#include "util/text.hpp"

namespace vmb {

// Hyper-V WMI helpers and PowerShell script builders. They are pure string or
// byte transformations and are kept outside the anonymous namespace so the
// unit tests can exercise them without vmms or a Hyper-V host.
namespace hyperv {

// Quotes a value as a PowerShell single-quoted literal.
std::string ps_quote(const std::string& value) {
  std::string out = "'";
  for (const char c : value) {
    if (c == '\'') out += "''";
    else out.push_back(c);
  }
  out.push_back('\'');
  return out;
}

namespace {

std::string wql_literal(const std::string& value) {
  std::string out = "'";
  for (const char c : value) {
    if (c == '\'') out += "''";
    else out.push_back(c);
  }
  out.push_back('\'');
  return out;
}

std::string vk_literal(std::uint32_t virtual_key) {
  std::ostringstream out;
  out << "0x" << std::hex << std::uppercase << std::setw(2) << std::setfill('0')
      << virtual_key;
  return out.str();
}

std::string vm_lookup_script(const std::string& hyperv_name) {
  return "$ns = 'root\\virtualization\\v2'\n"
         "$name = " + ps_quote(hyperv_name) + "\n"
         "$vm = @(Get-CimInstance -Namespace $ns -ClassName Msvm_ComputerSystem -Filter " +
         ps_quote("ElementName=" + wql_literal(hyperv_name)) +
         " -ErrorAction Stop) | Select-Object -First 1\n"
         "if ($null -eq $vm) { throw \"Hyper-V VM '$name' was not found in "
         "Msvm_ComputerSystem\" }\n";
}

std::string keyboard_lookup_script(const std::string& hyperv_name) {
  return vm_lookup_script(hyperv_name) + R"PS($kbd = @(Get-CimAssociatedInstance -InputObject $vm -ResultClassName Msvm_Keyboard -ErrorAction SilentlyContinue) | Select-Object -First 1
if ($null -eq $kbd) {
  $kbd = @(Get-CimInstance -Namespace $ns -ClassName Msvm_Keyboard -ErrorAction SilentlyContinue | Where-Object { $_.SystemName -eq $vm.Name }) | Select-Object -First 1
}
if ($null -eq $kbd) { throw "No Msvm_Keyboard is associated with Hyper-V VM '$name'" }
)PS";
}

std::string mouse_lookup_script(const std::string& hyperv_name) {
  return vm_lookup_script(hyperv_name) + R"PS($mouse = @(Get-CimAssociatedInstance -InputObject $vm -ResultClassName Msvm_SyntheticMouse -ErrorAction SilentlyContinue) | Select-Object -First 1
if ($null -eq $mouse) {
  $mouse = @(Get-CimInstance -Namespace $ns -ClassName Msvm_SyntheticMouse -ErrorAction SilentlyContinue | Where-Object { $_.SystemName -eq $vm.Name }) | Select-Object -First 1
}
if ($null -eq $mouse) { throw "No Msvm_SyntheticMouse is associated with Hyper-V VM '$name'" }
)PS";
}

std::string mouse_position_lines(int x, int y) {
  std::ostringstream out;
  out << "  $r = Invoke-CimMethod -InputObject $mouse -MethodName SetAbsolutePosition -Arguments @{ horizontalPosition = [int32]"
      << x << "; verticalPosition = [int32]" << y << " }\n";
  out << "  if ($r.ReturnValue -ne 0) { throw \"SetAbsolutePosition(" << x << ","
      << y << ") failed: ReturnValue=$($r.ReturnValue)\" }\n";
  return out.str();
}

}  // namespace

// Strict base64 decoder used for the RGB565 payload of screenshot responses.
// Whitespace is ignored (PowerShell serializers may wrap long strings); the
// standard alphabet and canonical trailing bits are required.
std::optional<std::vector<std::uint8_t>> base64_decode(std::string_view text) {
  const auto value_of = [](unsigned char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };

  std::string filtered;
  filtered.reserve(text.size());
  for (const char raw : text) {
    const unsigned char c = static_cast<unsigned char>(raw);
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    filtered.push_back(static_cast<char>(c));
  }
  if (filtered.empty()) return std::vector<std::uint8_t>{};
  if (filtered.size() % 4 != 0) return std::nullopt;

  std::vector<std::uint8_t> out;
  out.reserve((filtered.size() / 4) * 3);
  for (std::size_t i = 0; i < filtered.size(); i += 4) {
    const bool last_group = i + 4 == filtered.size();
    const unsigned char c0 = static_cast<unsigned char>(filtered[i]);
    const unsigned char c1 = static_cast<unsigned char>(filtered[i + 1]);
    const unsigned char c2 = static_cast<unsigned char>(filtered[i + 2]);
    const unsigned char c3 = static_cast<unsigned char>(filtered[i + 3]);
    const int v0 = value_of(c0);
    const int v1 = value_of(c1);
    if (v0 < 0 || v1 < 0) return std::nullopt;
    if (c2 == '=') {
      if (!last_group || c3 != '=' || (v1 & 0x0F) != 0) return std::nullopt;
      out.push_back(static_cast<std::uint8_t>((v0 << 2) | (v1 >> 4)));
      continue;
    }
    const int v2 = value_of(c2);
    if (v2 < 0) return std::nullopt;
    if (c3 == '=') {
      if (!last_group || (v2 & 0x03) != 0) return std::nullopt;
      out.push_back(static_cast<std::uint8_t>((v0 << 2) | (v1 >> 4)));
      out.push_back(
          static_cast<std::uint8_t>(((v1 & 0x0F) << 4) | (v2 >> 2)));
      continue;
    }
    const int v3 = value_of(c3);
    if (v3 < 0) return std::nullopt;
    out.push_back(static_cast<std::uint8_t>((v0 << 2) | (v1 >> 4)));
    out.push_back(static_cast<std::uint8_t>(((v1 & 0x0F) << 4) | (v2 >> 2)));
    out.push_back(static_cast<std::uint8_t>(((v2 & 0x03) << 6) | v3));
  }
  return out;
}

// Converts little-endian RGB565 pixels into the top-down BGRA frame used by the
// RFB server. GetVirtualSystemThumbnailImage commonly appends four extra bytes
// to the pixel buffer; only the first width*height*2 bytes are ever read here.
rfb::ScreenFrame rgb565_to_bgra(const std::uint8_t* data, std::size_t size, int width,
                                int height) {
  if (width <= 0 || height <= 0 || width > 65535 || height > 65535) {
    fail(ErrorCode::BackendError, "Hyper-V thumbnail has invalid dimensions",
         {{"width", width}, {"height", height}});
  }
  const std::size_t pixels =
      static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  const std::size_t needed = pixels * 2;
  if (data == nullptr || size < needed) {
    fail(ErrorCode::BackendError, "Hyper-V thumbnail RGB565 data is truncated",
         {{"width", width},
          {"height", height},
          {"expected_bytes", needed},
          {"actual_bytes", size}});
  }
  rfb::ScreenFrame frame;
  frame.width = width;
  frame.height = height;
  frame.pixels.resize(pixels * 4);
  for (std::size_t i = 0; i < pixels; ++i) {
    const std::uint16_t value =
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(data[i * 2]) |
                                   (static_cast<std::uint16_t>(data[i * 2 + 1]) << 8));
    const std::uint8_t r5 = static_cast<std::uint8_t>((value >> 11) & 0x1F);
    const std::uint8_t g6 = static_cast<std::uint8_t>((value >> 5) & 0x3F);
    const std::uint8_t b5 = static_cast<std::uint8_t>(value & 0x1F);
    frame.pixels[i * 4 + 0] =
        static_cast<std::uint8_t>((b5 << 3) | (b5 >> 2));
    frame.pixels[i * 4 + 1] =
        static_cast<std::uint8_t>((g6 << 2) | (g6 >> 4));
    frame.pixels[i * 4 + 2] =
        static_cast<std::uint8_t>((r5 << 3) | (r5 >> 2));
    frame.pixels[i * 4 + 3] = 255;
  }
  if (!frame.valid()) {
    fail(ErrorCode::BackendError, "Hyper-V thumbnail conversion produced an invalid frame",
         {{"width", width}, {"height", height}});
  }
  return frame;
}

// Maps the rfb key names accepted by the kernel onto Windows virtual-key codes.
std::optional<std::uint32_t> virtual_key_for_name(const std::string& raw) {
  const std::string name = text::to_lower(text::trim(raw));
  if (name.empty()) return std::nullopt;
  if (name.size() == 1) {
    const unsigned char c = static_cast<unsigned char>(name[0]);
    if (c >= 'a' && c <= 'z') return static_cast<std::uint32_t>(c - 'a' + 'A');
    if (c >= '0' && c <= '9') return static_cast<std::uint32_t>(c);
    return std::nullopt;
  }
  if (name == "enter" || name == "return") return 0x0D;
  if (name == "tab") return 0x09;
  if (name == "esc" || name == "escape") return 0x1B;
  if (name == "backspace") return 0x08;
  if (name == "delete" || name == "del") return 0x2E;
  if (name == "insert" || name == "ins") return 0x2D;
  if (name == "space") return 0x20;
  if (name == "home") return 0x24;
  if (name == "end") return 0x23;
  if (name == "left") return 0x25;
  if (name == "up") return 0x26;
  if (name == "right") return 0x27;
  if (name == "down") return 0x28;
  if (name == "pageup" || name == "pgup") return 0x21;
  if (name == "pagedown" || name == "pgdn") return 0x22;
  if (name == "ctrl" || name == "control") return 0x11;
  if (name == "alt") return 0x12;
  if (name == "shift") return 0x10;
  if (name == "win" || name == "meta" || name == "super") return 0x5B;
  if (name.size() >= 2 && name[0] == 'f') {
    bool digits = true;
    for (std::size_t i = 1; i < name.size(); ++i) {
      if (name[i] < '0' || name[i] > '9') digits = false;
    }
    if (digits) {
      int index = 0;
      for (std::size_t i = 1; i < name.size(); ++i) {
        index = index * 10 + (name[i] - '0');
        if (index > 12) return std::nullopt;
      }
      if (index >= 1) return 0x6Fu + static_cast<std::uint32_t>(index);
    }
  }
  return std::nullopt;
}

bool is_modifier_key(std::uint32_t virtual_key) {
  return virtual_key == 0x10 || virtual_key == 0x11 || virtual_key == 0x12 ||
         virtual_key == 0x5B;
}

// Windows path join for the host-side path of a remote VM. Forward slashes are
// accepted in configuration values; drive roots such as "C:\" keep their slash.
std::string join_remote_path(std::string base, const std::string& child) {
  const bool unc = base.size() >= 2 && base[0] == '\\' && base[1] == '\\';
  while (base.size() > 1 && (base.back() == '\\' || base.back() == '/')) {
    if (base.size() == 3 && base[1] == ':') break;
    if (unc && base.size() == 2) break;
    base.pop_back();
  }
  if (base.empty()) base = ".";
  if (base.back() != '\\' && base.back() != '/') base.push_back('\\');
  return base + child;
}

std::string screenshot_script(const std::string& hyperv_name) {
  return vm_lookup_script(hyperv_name) + R"PS($sd = @(Get-CimAssociatedInstance -InputObject $vm -ResultClassName Msvm_VirtualSystemSettingData -ErrorAction SilentlyContinue) | Where-Object { $_.VirtualSystemType -eq 'Microsoft:Hyper-V:System:Realized' } | Select-Object -First 1
if ($null -eq $sd) { throw "No realized Msvm_VirtualSystemSettingData was found for Hyper-V VM '$name'" }
function Get-VmbVideoHeads {
  $found = @()
  foreach ($cls in @('Msvm_SyntheticDisplayController', 'Msvm_S3DisplayController')) {
    foreach ($controller in @(Get-CimAssociatedInstance -InputObject $sd -ResultClassName $cls -ErrorAction SilentlyContinue)) {
      $found += @(Get-CimAssociatedInstance -InputObject $controller -ResultClassName Msvm_VideoHead -ErrorAction SilentlyContinue)
    }
  }
  if ($found.Count -eq 0) {
    foreach ($cls in @('Msvm_SyntheticDisplayController', 'Msvm_S3DisplayController')) {
      foreach ($controller in @(Get-CimAssociatedInstance -InputObject $vm -ResultClassName $cls -ErrorAction SilentlyContinue)) {
        $found += @(Get-CimAssociatedInstance -InputObject $controller -ResultClassName Msvm_VideoHead -ErrorAction SilentlyContinue)
      }
    }
  }
  if ($found.Count -eq 0) {
    $found = @(Get-CimAssociatedInstance -InputObject $vm -ResultClassName Msvm_VideoHead -ErrorAction SilentlyContinue)
  }
  return ,$found
}
$heads = Get-VmbVideoHeads
if ($heads.Count -eq 0) { throw "No Msvm_VideoHead was found for Hyper-V VM '$name'" }
$svc = @(Get-CimInstance -Namespace $ns -ClassName Msvm_VirtualSystemManagementService -ErrorAction Stop) | Select-Object -First 1
if ($null -eq $svc) { throw "Msvm_VirtualSystemManagementService is unavailable" }
$kbd = $null
$lastReturnValue = -1
$lastShiftReturnValue = -1
$image = $null
$width = 0
$height = 0
for ($attempt = 0; $attempt -lt 8; $attempt++) {
  $w = [uint32]0
  $h = [uint32]0
  foreach ($head in @($heads)) {
    $currentWidth = [uint32]$head.CurrentHorizontalResolution
    $currentHeight = [uint32]$head.CurrentVerticalResolution
    if ($currentWidth -gt 0 -and $currentHeight -gt 0) { $w = $currentWidth; $h = $currentHeight; break }
  }
  if ($w -gt 0 -and $h -gt 0) {
    if ($w -gt 65535) { $w = 65535 }
    if ($h -gt 65535) { $h = 65535 }
    $r = Invoke-CimMethod -InputObject $svc -MethodName GetVirtualSystemThumbnailImage -Arguments @{ TargetSystem = [CimInstance]$sd; WidthPixels = [uint16]$w; HeightPixels = [uint16]$h }
    $lastReturnValue = [int]$r.ReturnValue
    if ($lastReturnValue -eq 0) { $image = $r; $width = [int]$w; $height = [int]$h; break }
    if ($lastReturnValue -eq 4096) { throw "GetVirtualSystemThumbnailImage returned 4096 (asynchronous job started), which this bridge does not support" }
  }
  # A sleeping display can report a zero resolution or reject the capture. Shift
  # does not type into the guest; it wakes the console, so retry after a short wait.
  if ($null -eq $kbd) {
    $kbd = @(Get-CimAssociatedInstance -InputObject $vm -ResultClassName Msvm_Keyboard -ErrorAction SilentlyContinue) | Select-Object -First 1
    if ($null -eq $kbd) {
      $kbd = @(Get-CimInstance -Namespace $ns -ClassName Msvm_Keyboard -ErrorAction SilentlyContinue | Where-Object { $_.SystemName -eq $vm.Name }) | Select-Object -First 1
    }
  }
  if ($null -ne $kbd) {
    try {
      $shift = Invoke-CimMethod -InputObject $kbd -MethodName TypeKey -Arguments @{ keyCode = [uint32]0x10 }
      $lastShiftReturnValue = [int]$shift.ReturnValue
    } catch {
      $lastShiftReturnValue = -2
    }
  }
  Start-Sleep -Milliseconds 1500
  $heads = @(Get-CimAssociatedInstance -InputObject $vm -ResultClassName Msvm_VideoHead -ErrorAction SilentlyContinue)
  if ($heads.Count -eq 0) { $heads = Get-VmbVideoHeads }
}
if ($null -eq $image) { throw "GetVirtualSystemThumbnailImage failed for Hyper-V VM '$name' (last ReturnValue=$lastReturnValue, last Shift TypeKey ReturnValue=$lastShiftReturnValue); the VM must be running and its display must have a readable resolution" }
$bytes = [byte[]]$image.ImageData
if ($null -eq $bytes) { throw "GetVirtualSystemThumbnailImage returned no ImageData" }
$byteCount = [int]($width * $height * 2)
if ($bytes.Length -lt $byteCount) { throw "GetVirtualSystemThumbnailImage returned $($bytes.Length) bytes; expected at least $byteCount for ${width}x${height} RGB565" }
$encoded = [Convert]::ToBase64String($bytes, 0, $byteCount)
@{ ok = $true; width = $width; height = $height; data = $encoded } | ConvertTo-Json -Compress
)PS";
}

std::string key_script(const std::string& hyperv_name, std::uint32_t virtual_key) {
  const std::string literal = vk_literal(virtual_key);
  std::string script = keyboard_lookup_script(hyperv_name);
  script += "  $r = Invoke-CimMethod -InputObject $kbd -MethodName TypeKey -Arguments @{ keyCode = [uint32]" +
            literal + " }\n";
  script += "  if ($r.ReturnValue -ne 0) { throw \"TypeKey(" + literal +
            ") failed: ReturnValue=$($r.ReturnValue)\" }\n";
  script += "  @{ ok = $true } | ConvertTo-Json -Compress\n";
  return script;
}

std::string combo_script(const std::string& hyperv_name,
                         const std::vector<std::uint32_t>& keys) {
  std::string script = keyboard_lookup_script(hyperv_name);
  script += "  $keys = @(";
  for (std::size_t i = 0; i < keys.size(); ++i) {
    if (i != 0) script += ", ";
    script += vk_literal(keys[i]);
  }
  script += ")\n";
  script += R"PS(  $pressed = @()
  $releaseError = $null
  try {
    foreach ($vk in $keys) {
      $r = Invoke-CimMethod -InputObject $kbd -MethodName PressKey -Arguments @{ keyCode = [uint32]$vk }
      if ($r.ReturnValue -ne 0) { throw ("PressKey(0x{0:X}) failed: ReturnValue={1}" -f [int]$vk, $r.ReturnValue) }
      $pressed += [uint32]$vk
      Start-Sleep -Milliseconds 30
    }
  } finally {
    for ($i = $pressed.Count - 1; $i -ge 0; $i--) {
      $vk = $pressed[$i]
      try {
        $rr = Invoke-CimMethod -InputObject $kbd -MethodName ReleaseKey -Arguments @{ keyCode = [uint32]$vk }
        if ($rr.ReturnValue -ne 0 -and $null -eq $releaseError) { $releaseError = ("ReleaseKey(0x{0:X}) failed: ReturnValue={1}" -f [int]$vk, $rr.ReturnValue) }
      } catch {
        if ($null -eq $releaseError) { $releaseError = ("ReleaseKey(0x{0:X}) failed: {1}" -f [int]$vk, $_.Exception.Message) }
      }
      Start-Sleep -Milliseconds 30
    }
  }
  if ($null -ne $releaseError) { throw $releaseError }
)PS";
  script += "  @{ ok = $true } | ConvertTo-Json -Compress\n";
  return script;
}

struct TextOperation {
  enum class Kind { Text, Key };
  Kind kind = Kind::Text;
  std::string text;
  std::uint32_t virtual_key = 0;
};

std::string text_batch_script(const std::string& hyperv_name,
                              const std::vector<TextOperation>& operations) {
  std::string script = keyboard_lookup_script(hyperv_name);
  for (const auto& operation : operations) {
    if (operation.kind == TextOperation::Kind::Text) {
      script += "  $r = Invoke-CimMethod -InputObject $kbd -MethodName TypeText -Arguments @{ asciiText = " +
                ps_quote(operation.text) + " }\n";
      script += "  if ($r.ReturnValue -ne 0) { throw \"TypeText failed: "
                "ReturnValue=$($r.ReturnValue)\" }\n";
    } else {
      const std::string literal = vk_literal(operation.virtual_key);
      script += "  $r = Invoke-CimMethod -InputObject $kbd -MethodName TypeKey -Arguments @{ keyCode = [uint32]" +
                literal + " }\n";
      script += "  if ($r.ReturnValue -ne 0) { throw \"TypeKey(" + literal +
                ") failed: ReturnValue=$($r.ReturnValue)\" }\n";
    }
  }
  script += "  @{ ok = $true } | ConvertTo-Json -Compress\n";
  return script;
}

std::string move_script(const std::string& hyperv_name, int x, int y) {
  return mouse_lookup_script(hyperv_name) + mouse_position_lines(x, y) +
         "  @{ ok = $true } | ConvertTo-Json -Compress\n";
}

std::string click_script(const std::string& hyperv_name, int x, int y, int button_index,
                         bool double_click) {
  std::string script = mouse_lookup_script(hyperv_name) + mouse_position_lines(x, y);
  script += "  Start-Sleep -Milliseconds 30\n";
  const int clicks = double_click ? 2 : 1;
  for (int i = 0; i < clicks; ++i) {
    const std::string index = std::to_string(button_index);
    script += "  $r = Invoke-CimMethod -InputObject $mouse -MethodName ClickButton -Arguments @{ buttonIndex = [uint32]" +
              index + " }\n";
    script += "  if ($r.ReturnValue -ne 0) { throw \"ClickButton(" + index +
              ") failed: ReturnValue=$($r.ReturnValue)\" }\n";
    if (i + 1 < clicks) script += "  Start-Sleep -Milliseconds 60\n";
  }
  script += "  @{ ok = $true } | ConvertTo-Json -Compress\n";
  return script;
}

std::string wheel_script(const std::string& hyperv_name, int x, int y, int delta) {
  std::string script = mouse_lookup_script(hyperv_name) + mouse_position_lines(x, y);
  script += "  Start-Sleep -Milliseconds 30\n";
  script += "  $r = Invoke-CimMethod -InputObject $mouse -MethodName SetScrollPosition -Arguments @{ scrollPositionDelta = [int32]" +
            std::to_string(delta) + " }\n";
  script += "  if ($r.ReturnValue -ne 0) { throw \"SetScrollPosition(" +
            std::to_string(delta) + ") failed: ReturnValue=$($r.ReturnValue)\" }\n";
  script += "  @{ ok = $true } | ConvertTo-Json -Compress\n";
  return script;
}

}  // namespace hyperv

namespace {

using hyperv::ps_quote;

std::string base64_encode(const unsigned char* data, std::size_t size) {
  static const char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((size + 2) / 3) * 4);
  std::size_t index = 0;
  while (index + 2 < size) {
    const std::uint32_t block = (static_cast<std::uint32_t>(data[index]) << 16) |
                                (static_cast<std::uint32_t>(data[index + 1]) << 8) |
                                static_cast<std::uint32_t>(data[index + 2]);
    out.push_back(kAlphabet[(block >> 18) & 0x3F]);
    out.push_back(kAlphabet[(block >> 12) & 0x3F]);
    out.push_back(kAlphabet[(block >> 6) & 0x3F]);
    out.push_back(kAlphabet[block & 0x3F]);
    index += 3;
  }
  if (index < size) {
    std::uint32_t block = static_cast<std::uint32_t>(data[index]) << 16;
    if (index + 1 < size) block |= static_cast<std::uint32_t>(data[index + 1]) << 8;
    out.push_back(kAlphabet[(block >> 18) & 0x3F]);
    out.push_back(kAlphabet[(block >> 12) & 0x3F]);
    out.push_back(index + 1 < size ? kAlphabet[(block >> 6) & 0x3F] : '=');
    out.push_back('=');
  }
  return out;
}

std::string base64_utf16le(const std::string& utf8) {
  const std::wstring wide = text::to_wide(utf8);
  std::vector<unsigned char> bytes(wide.size() * 2);
  if (!wide.empty()) {
    std::memcpy(bytes.data(), wide.data(), bytes.size());
  }
  return base64_encode(bytes.data(), bytes.size());
}

std::string base64_bytes(const std::string& text) {
  return base64_encode(reinterpret_cast<const unsigned char*>(text.data()), text.size());
}

std::string powershell_path() {
  const std::string override_path = probe::environment_utf8(L"VMBRIDGE_POWERSHELL");
  if (!override_path.empty()) return override_path;
  const std::string root = probe::environment_utf8(L"SystemRoot");
  return (root.empty() ? std::string("C:\\Windows") : root) +
         "\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
}

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

Json parse_json_output(const std::string& stdout_text) {
  const std::string text = text::trim(stdout_text);
  if (text.empty()) {
    fail(ErrorCode::BackendError, "PowerShell returned no JSON output");
  }
  try {
    return Json::parse(text);
  } catch (...) {
    // Some hosts prepend a BOM or a warning line; take the last JSON-looking line.
    std::istringstream lines(text);
    std::string line;
    std::string last;
    while (std::getline(lines, line)) {
      line = text::trim(line);
      if (!line.empty() && (line.front() == '{' || line.front() == '[')) last = line;
    }
    if (!last.empty()) {
      try {
        return Json::parse(last);
      } catch (...) {
      }
    }
  }
  fail(ErrorCode::BackendError, "PowerShell returned malformed JSON",
       {{"stdout", stdout_text}});
}

std::filesystem::path record_dir(const BackendEnv& env, const std::string& ref) {
  return env.paths->images_dir / "hyperv" / ref;
}

std::string absolute_utf8(const std::filesystem::path& path) {
  std::error_code ec;
  const auto absolute = std::filesystem::absolute(path, ec);
  return path_to_utf8(ec ? path : absolute);
}

Json load_record(const BackendEnv& env, const std::string& ref) {
  const auto path = record_dir(env, ref) / "vm.json";
  const std::string text = read_file(path);
  if (text.empty()) {
    fail(ErrorCode::BackendError, "Hyper-V VM record is missing: " + ref,
         {{"ref", ref}, {"path", path_to_utf8(path)}});
  }
  try {
    const Json document = Json::parse(text);
    if (!document.is_object()) throw std::runtime_error("not an object");
    return document;
  } catch (const std::exception&) {
    fail(ErrorCode::BackendError, "Hyper-V VM record is corrupt: " + ref, {{"ref", ref}});
  }
}

void save_record(const BackendEnv& env, const std::string& ref, Json& document) {
  const auto path = record_dir(env, ref) / "vm.json";
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    fail(ErrorCode::BackendError, "Cannot write the Hyper-V VM record",
         {{"ref", ref}, {"path", path_to_utf8(path)}});
  }
  document["updated_at"] = text::now_iso8601();
  out << document.dump(2);
}

void run_hyperv(const BackendEnv& env, const std::string& body, int timeout_ms,
                const char* what, Json* result = nullptr) {
  std::string script =
      "$ErrorActionPreference = 'Stop'\n"
      "$ProgressPreference = 'SilentlyContinue'\n"
      "try {\n" + body + "\n} catch {\n"
      "  @{ ok = $false; error = $_.Exception.Message } | ConvertTo-Json -Compress\n"
      "}\n";

  const std::string endpoint =
      env.store != nullptr ? env.store->meta_get("hyperv.endpoint") : std::string();
  std::string wrapper = script;
  if (!endpoint.empty()) {
    const std::string inner = base64_bytes(script);
    wrapper =
        "$ErrorActionPreference = 'Stop'\n"
        "try {\n"
        "  Invoke-Command -ComputerName " + ps_quote(endpoint) +
        " -ScriptBlock { param($s) Invoke-Expression ([Text.Encoding]::UTF8.GetString("
        "[Convert]::FromBase64String($s))) } -ArgumentList " + ps_quote(inner) + "\n"
        "} catch {\n"
        "  @{ ok = $false; error = $_.Exception.Message } | ConvertTo-Json -Compress\n"
        "}\n";
  }

  const std::string encoded = base64_utf16le(wrapper);
  const std::string command_line =
      quote_argument(powershell_path()) +
      " -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand " +
      encoded;
  const ProcessResult process = run_process(command_line, {}, {}, timeout_ms);
  if (!process.launched) {
    fail(ErrorCode::BackendError,
         std::string("Could not start PowerShell for ") + what + " (Win32 error " +
             std::to_string(process.last_error) + ")",
         {{"last_error", process.last_error}});
  }
  if (process.timed_out) {
    fail(ErrorCode::BackendError, std::string("PowerShell timed out during ") + what);
  }
  const std::string stdout_text = text::from_ansi(process.stdout_text);
  const Json parsed = parse_json_output(stdout_text);
  if (!parsed.is_object() || !parsed.value("ok", false)) {
    const std::string message =
        parsed.is_object() ? parsed.value("error", std::string("Hyper-V command failed"))
                           : std::string("Hyper-V command failed");
    fail(ErrorCode::BackendError, std::string("Hyper-V ") + what + ": " + message,
         {{"backend", "hyperv"},
          {"stderr", text::from_ansi(process.stderr_text)},
          {"stdout", stdout_text}});
  }
  if (result != nullptr) *result = parsed;
}

std::string state_from_vm(const BackendEnv& env, const std::string& hyperv_name) {
  const std::string body =
      "  $vm = Get-VM -Name " + ps_quote(hyperv_name) + " -ErrorAction Stop\n"
      "  @{ ok = $true; state = $vm.State.ToString() } | ConvertTo-Json -Compress\n";
  Json result;
  run_hyperv(env, body, 60000, "state", &result);
  return result.value("state", std::string("Unknown"));
}

std::string mapped_state(const std::string& raw) {
  if (raw == "Running" || raw == "Starting" || raw == "Stopping" ||
      raw == "Resetting" || raw == "Snapshotting") {
    return "running";
  }
  if (raw == "Paused") return "paused";
  if (raw == "Saved") return "saved";
  if (raw == "Off") return "off";
  return "unknown";
}

std::string wait_state(const BackendEnv& env, const std::string& name,
                       const std::string& expected, int attempts) {
  std::string last;
  for (int attempt = 0; attempt < attempts; ++attempt) {
    last = mapped_state(state_from_vm(env, name));
    if (last == expected) return last;
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
  return last;
}

std::vector<SnapshotInfo> hyperv_list_snapshots(const BackendEnv& env,
                                                const Json& record) {
  const std::string hyperv_name = record.value("hyperv_name", std::string());
  const std::string body =
      "  $items = @(Get-VMSnapshot -VMName " + ps_quote(hyperv_name) +
      " -ErrorAction SilentlyContinue | ForEach-Object {\n"
      "    @{ name = $_.Name; "
      "created_at = $_.CreationTime.ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ'); "
      "snapshot_type = $_.SnapshotType.ToString(); parent = $_.ParentSnapshotName; "
      "is_saved = [bool]$_.IsSaved }\n"
      "  })\n"
      "  @{ ok = $true; snapshots = $items } | ConvertTo-Json -Depth 6 -Compress\n";
  Json result;
  run_hyperv(env, body, 60000, "snapshot list", &result);
  Json items = Json::array();
  if (result.contains("snapshots")) {
    if (result["snapshots"].is_array()) {
      items = result["snapshots"];
    } else if (result["snapshots"].is_object()) {
      items.push_back(result["snapshots"]);
    }
  }
  const Json metadata =
      record.contains("snapshots") && record["snapshots"].is_object()
          ? record["snapshots"]
          : Json::object();
  std::vector<SnapshotInfo> out;
  for (const auto& item : items) {
    if (!item.is_object()) continue;
    SnapshotInfo info;
    info.name = item.value("name", std::string());
    if (info.name.empty()) continue;
    info.created_at = item.value("created_at", std::string());
    const std::string snapshot_type = item.value("snapshot_type", std::string());
    if (!snapshot_type.empty()) info.extra["snapshot_type"] = snapshot_type;
    if (item.contains("parent") && item["parent"].is_string() &&
        !item["parent"].get<std::string>().empty()) {
      info.extra["parent"] = item["parent"];
    }
    if (item.contains("is_saved") && item["is_saved"].is_boolean()) {
      info.extra["is_saved"] = item["is_saved"];
    }
    if (metadata.contains(info.name) && metadata[info.name].is_object()) {
      const Json& meta = metadata[info.name];
      info.description = meta.value("description", std::string());
      const std::string created_at = meta.value("created_at", std::string());
      if (!created_at.empty()) info.created_at = created_at;
      info.state = meta.value("state", std::string());
    }
    out.push_back(std::move(info));
  }
  return out;
}

const SnapshotInfo* find_hyperv_snapshot(const std::vector<SnapshotInfo>& snapshots,
                                         const std::string& name) {
  for (const auto& snapshot : snapshots) {
    if (snapshot.name == name) return &snapshot;
  }
  return nullptr;
}

bool local_service_available() { return probe::service_running(L"vmms"); }

bool is_remote_env(const BackendEnv& env) {
  return env.store != nullptr && !env.store->meta_get("hyperv.endpoint").empty();
}

std::string remote_root(const BackendEnv& env) {
  std::string root =
      env.store != nullptr ? env.store->meta_get("hyperv.root") : std::string();
  root = text::trim(root);
  if (root.empty()) root = "C:\\ProgramData\\vmbridge\\images\\hyperv";
  return root;
}

void validate_pointer_coordinates(int x, int y) {
  if (x < 0 || y < 0) {
    fail(ErrorCode::InvalidArgument,
         "Hyper-V mouse coordinates are absolute pixels and must be non-negative",
         {{"x", x}, {"y", y}});
  }
}

class HyperVBackend final : public Backend {
 public:
  std::string id() const override { return "hyperv"; }
  std::string display_key() const override { return "backend.hyperv"; }
  std::vector<std::string> modes() const override { return {"local", "remote"}; }
  bool implemented() const override { return true; }

  bool available(std::string* reason) const override {
    const std::string endpoint =
        env_.store != nullptr ? env_.store->meta_get("hyperv.endpoint") : std::string();
    if (!endpoint.empty()) {
      if (reason != nullptr) reason->clear();
      return true;
    }
    if (local_service_available()) {
      if (reason != nullptr) reason->clear();
      return true;
    }
    if (reason != nullptr) {
      *reason =
          "Hyper-V Virtual Machine Management service (vmms) is not running; enable "
          "Hyper-V or configure a remote endpoint with `vmbridge setup --backend hyperv "
          "--endpoint <host>`";
    }
    return false;
  }

  std::string version() const override { return "windows"; }

  Capabilities capabilities() const override {
    const bool remote = is_remote_env(env_);
    Capabilities caps;
    caps.create = true;
    caps.configure = true;
    caps.snapshot = true;
    caps.remote_connect = true;
    caps.sandbox_disks = !remote;
    // GetVirtualSystemThumbnailImage is requested at the guest's current
    // Msvm_VideoHead resolution: a full-size native WMI console capture, without a
    // guest agent. Keyboard and pointer input are injected through WMI devices.
    caps.screenshot = ScreenshotLevel::Full;
    caps.input = InputLevel::Full;
    caps.preset_style = remote ? "none" : "vhdx-parent";
    caps.extra = Json{
        {"note", "Hyper-V PowerShell module and native WMI v2 (root\\virtualization\\v2): "
                 "lifecycle and checkpoints (Checkpoint-VM/Get-VMSnapshot/"
                 "Restore-VMSnapshot/Remove-VMSnapshot); screenshots use "
                 "Msvm_VirtualSystemManagementService.GetVirtualSystemThumbnailImage at "
                 "the current Msvm_VideoHead resolution (native WMI, not a guest agent); "
                 "full keyboard and mouse input use Msvm_Keyboard and "
                 "Msvm_SyntheticMouse. Local VHDX differencing-disk presets are disabled "
                 "when hyperv.endpoint is set; remote VM files live under remote "
                 "hyperv.root (default C:\\ProgramData\\vmbridge\\images\\hyperv) and ISO "
                 "paths must be visible on the remote host. --extra gen2 builds a "
                 "generation-2 VM, --extra switch=<name> selects a virtual switch"}};
    return caps;
  }

  PrivilegeLevel required_privilege(const std::string& op) const override {
    (void)op;
    return PrivilegeLevel::Admin;
  }

  std::string privilege_reason(const std::string& op) const override {
    (void)op;
    return "Hyper-V WMI, VHDX differencing and vmms operations require an elevated "
           "administrator token";
  }

  std::string export_format() const override { return "vhdx"; }
  bool supports_preset_export() const override { return !is_remote_env(env_); }
  bool supports_screen() const override { return true; }

  std::string create(const BackendEnv& env, const VmSpec& spec) override {
    std::string reason;
    if (!available(&reason)) {
      fail(ErrorCode::BackendUnavailable, "Hyper-V is not available: " + reason,
           {{"backend", id()}, {"reason", reason}, {"available", false}});
    }
    const bool remote = is_remote_env(env);
    if (remote && spec.extra.contains("disk_path")) {
      fail(ErrorCode::BackendUnsupported,
           "Remote Hyper-V nodes cannot attach a local preset disk (disk_path); local "
           "VHDX presets are disabled while hyperv.endpoint is set",
           {{"backend", id()}, {"capability", "preset"}});
    }
    // In remote mode the ISO path is resolved by the Hyper-V node, not by this
    // process, so it must be a path (or share) visible on that node.
    if (!remote && !spec.iso.empty() &&
        !std::filesystem::is_regular_file(path_from_utf8(spec.iso))) {
      fail(ErrorCode::NotFound, "ISO image not found: " + spec.iso, {{"iso", spec.iso}});
    }
    const std::string ref = text::new_id(12);
    const std::string hyperv_name = "vmbridge-" + ref;
    const auto dir = record_dir(env, ref);
    const auto vm_files = dir / "vm";
    const std::string vm_dir_path =
        remote ? hyperv::join_remote_path(remote_root(env), ref)
               : absolute_utf8(vm_files);
    const bool preset_disk = !remote && spec.extra.contains("disk_path") &&
                             spec.extra["disk_path"].is_string();
    try {
      if (!remote) {
        std::error_code ec;
        std::filesystem::create_directories(vm_files, ec);
        if (ec) {
          fail(ErrorCode::BackendError, "Cannot create the Hyper-V VM directory",
               {{"path", path_to_utf8(vm_files)}, {"reason", ec.message()}});
        }
      }

      std::string disk_path;
      if (preset_disk) {
        disk_path = spec.extra["disk_path"].get<std::string>();
        if (!std::filesystem::is_regular_file(path_from_utf8(disk_path))) {
          fail(ErrorCode::BackendError, "Preset child disk is missing: " + disk_path,
               {{"ref", ref}, {"disk_path", disk_path}});
        }
      } else if (remote) {
        disk_path = hyperv::join_remote_path(vm_dir_path, "disk.vhdx");
      } else {
        disk_path = absolute_utf8(dir / "disk.vhdx");
      }
      const bool gen2 = spec.extra.value("gen2", false);
      const std::string switch_name =
          spec.extra.value("switch", std::string("Default Switch"));
      const std::string ostype_note = spec.extra.value("guest_os", std::string());
      std::ostringstream body;
      body << "  $name = " << ps_quote(hyperv_name) << "\n";
      body << "  $vmDir = " << ps_quote(vm_dir_path) << "\n";
      body << "  $disk = " << ps_quote(disk_path) << "\n";
      body << "  $iso = " << ps_quote(spec.iso) << "\n";
      body << "  $switch = " << ps_quote(switch_name) << "\n";
      if (remote) {
        // The local record directory is not visible to the Hyper-V node; create
        // the VM's directory on the node before New-VHD/New-VM write into it.
        body << "  New-Item -ItemType Directory -Path $vmDir -Force | Out-Null\n";
      }
      if (!preset_disk) {
        body << "  New-VHD -Path $disk -SizeBytes " << (static_cast<long long>(spec.disk_gb) * 1024LL * 1024LL * 1024LL)
             << " -Dynamic | Out-Null\n";
      }
      body << "  $net = " << ps_quote(spec.net == "none" ? "none" : "nat") << "\n";
      body << "  $vmArgs = @{ Name = $name; Path = $vmDir; MemoryStartupBytes = "
           << (static_cast<long long>(spec.mem_mb) * 1024LL * 1024LL)
           << "; Generation = " << (gen2 ? 2 : 1) << "; NoVHD = $true }\n";
      body << "  if ($net -ne 'none') {\n"
              "    $sw = Get-VMSwitch -Name $switch -ErrorAction SilentlyContinue\n"
              "    if ($null -eq $sw) { throw \"virtual switch '$switch' was not found\" }\n"
              "    $vmArgs.SwitchName = $sw.Name\n"
              "  }\n";
      body << "  New-VM @vmArgs | Out-Null\n";
      body << "  Add-VMHardDiskDrive -VMName $name -Path $disk\n";
      body << "  if ($iso -ne '') {\n"
              "    $dvd = Add-VMDvdDrive -VMName $name -Path $iso\n"
              "    if (" << (gen2 ? "$true" : "$false") << ") {\n"
              "      Set-VMFirmware -VMName $name -FirstBootDevice $dvd -EnableSecureBoot Off\n"
              "    }\n"
              "  }\n";
      body << "  if (" << (spec.cpu > 0 ? spec.cpu : 1) << " -gt 1) { Set-VM -Name $name -ProcessorCount "
           << (spec.cpu > 0 ? spec.cpu : 1) << " }\n";
      body << "  if (" << (ostype_note.empty() ? std::string("$false") : std::string("$true"))
           << ") { Set-VM -Name $name -Notes " << ps_quote(ostype_note) << " }\n";
      body << "  @{ ok = $true; name = $name; state = (Get-VM -Name $name).State.ToString() } | ConvertTo-Json -Compress\n";
      Json result;
      run_hyperv(env, body.str(), 120000, "create", &result);

      Json record = Json::object();
      record["ref"] = ref;
      record["name"] = spec.name;
      record["hyperv_name"] = hyperv_name;
      record["state"] = mapped_state(result.value("state", std::string("Off")));
      record["disk_path"] = disk_path;
      record["iso"] = spec.iso;
      record["cpu"] = spec.cpu;
      record["mem_mb"] = spec.mem_mb;
      record["disk_gb"] = spec.disk_gb;
      record["net"] = spec.net == "none" ? "none" : "nat";
      record["gen"] = gen2 ? 2 : 1;
      record["switch"] = switch_name;
      record["preset_id"] = spec.preset_id;
      record["vm_dir"] = vm_dir_path;
      if (remote) record["remote"] = true;
      record["created_at"] = text::now_iso8601();
      save_record(env, ref, record);
      return ref;
    } catch (...) {
      try {
        std::string cleanup =
            "  Remove-VM -Name " + ps_quote(hyperv_name) +
            " -Force -ErrorAction SilentlyContinue\n";
        if (remote) {
          cleanup += "  if (Test-Path -LiteralPath " + ps_quote(vm_dir_path) +
                     ") { Remove-Item -LiteralPath " + ps_quote(vm_dir_path) +
                     " -Recurse -Force -ErrorAction SilentlyContinue }\n";
        }
        cleanup += "  @{ ok = $true } | ConvertTo-Json -Compress\n";
        run_hyperv(env, cleanup, 60000, "create cleanup");
      } catch (const Error&) {
      }
      std::error_code ignored;
      std::filesystem::remove_all(dir, ignored);
      throw;
    }
  }

  void destroy(const BackendEnv& env, const std::string& ref) override {
    if (std::filesystem::exists(record_dir(env, ref) / "vm.json")) {
      const Json record = load_record(env, ref);
      const std::string name = record.value("hyperv_name", std::string());
      const bool remote_record = record.value("remote", false) && is_remote_env(env);
      const std::string vm_dir = record.value("vm_dir", std::string());
      if (!name.empty() || (remote_record && !vm_dir.empty())) {
        std::ostringstream body;
        if (!name.empty()) {
          body << "  $vm = Get-VM -Name " << ps_quote(name) << " -ErrorAction SilentlyContinue\n"
                  "  if ($null -ne $vm) {\n"
                  "    if ($vm.State -ne 'Off') { Stop-VM -Name " << ps_quote(name) << " -TurnOff -Force -ErrorAction SilentlyContinue }\n"
                  "    Remove-VM -Name " << ps_quote(name) << " -Force\n"
                  "  }\n";
        }
        if (remote_record && !vm_dir.empty()) {
          // Remote VM files live outside the local record directory; remove the
          // directory this backend created on the node along with the VM.
          body << "  if (Test-Path -LiteralPath " << ps_quote(vm_dir)
               << ") { Remove-Item -LiteralPath " << ps_quote(vm_dir)
               << " -Recurse -Force -ErrorAction SilentlyContinue }\n";
        }
        body << "  @{ ok = $true } | ConvertTo-Json -Compress\n";
        try {
          run_hyperv(env, body.str(), 120000, "destroy");
        } catch (const Error&) {
        }
      }
    }
    std::error_code ec;
    std::filesystem::remove_all(record_dir(env, ref), ec);
    if (ec && std::filesystem::exists(record_dir(env, ref))) {
      fail(ErrorCode::BackendError, "Cannot remove the Hyper-V VM directory",
           {{"ref", ref}, {"path", path_to_utf8(record_dir(env, ref))},
            {"reason", ec.message()}});
    }
  }

  void power(const BackendEnv& env, const std::string& ref,
             const std::string& action) override {
    Json record = load_record(env, ref);
    const std::string name = record.value("hyperv_name", std::string());
    const std::string current = mapped_state(state_from_vm(env, name));
    std::string body;
    if (action == "start" || (action == "resume" && current == "off")) {
      if (current == "running") {
        record["state"] = current;
        save_record(env, ref, record);
        return;
      }
      if (current == "paused") {
        body = "  Resume-VM -Name " + ps_quote(name) +
               " -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
      } else {
        body = "  Start-VM -Name " + ps_quote(name) +
               " -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
      }
    } else if (action == "pause") {
      if (current != "running") {
        fail(ErrorCode::Conflict, "The Hyper-V VM is not running",
             {{"ref", ref}, {"state", current}});
      }
      body = "  Suspend-VM -Name " + ps_quote(name) +
             " -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
    } else if (action == "resume") {
      if (current == "paused") {
        body = "  Resume-VM -Name " + ps_quote(name) +
               " -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
      } else if (current == "saved") {
        body = "  Start-VM -Name " + ps_quote(name) +
               " -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
      } else if (current == "running") {
        record["state"] = "running";
        save_record(env, ref, record);
        return;
      } else {
        fail(ErrorCode::Conflict, "The Hyper-V VM cannot be resumed from state " + current,
             {{"ref", ref}, {"state", current}});
      }
    } else if (action == "shutdown") {
      if (current == "off") {
        record["state"] = "off";
        save_record(env, ref, record);
        return;
      }
      if (current == "saved") {
        fail(ErrorCode::Conflict, "A saved Hyper-V VM has no running guest to shut down",
             {{"ref", ref}, {"state", current}});
      }
      if (current == "paused") {
        run_hyperv(env, "  Resume-VM -Name " + ps_quote(name) +
                            " -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n",
                   60000, "shutdown resume");
      }
      body = "  Stop-VM -Name " + ps_quote(name) +
             " -Force -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
    } else if (action == "stop" || action == "force-stop") {
      if (current == "saved") {
        body = "  Start-VM -Name " + ps_quote(name) +
               " -ErrorAction Stop\n  Start-Sleep -Milliseconds 500\n  Stop-VM -Name " +
               ps_quote(name) +
               " -TurnOff -Force -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
      } else if (current == "running" || current == "paused") {
        body = "  Stop-VM -Name " + ps_quote(name) +
               " -TurnOff -Force -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
      } else {
        record["state"] = "off";
        save_record(env, ref, record);
        return;
      }
    } else {
      fail(ErrorCode::InvalidArgument, "Unsupported Hyper-V power action: " + action,
           {{"action", action}});
    }
    run_hyperv(env, body, 120000, "power");
    const std::string expected =
        action == "shutdown" || action == "stop" || action == "force-stop"
            ? "off"
            : action == "pause" ? "paused" : "running";
    (void)wait_state(env, name, expected, 60);
    record["state"] = mapped_state(state_from_vm(env, name));
    save_record(env, ref, record);
  }

  VmRuntimeState state(const BackendEnv& env, const std::string& ref) override {
    Json record = load_record(env, ref);
    const std::string name = record.value("hyperv_name", std::string());
    const std::string next = mapped_state(state_from_vm(env, name));
    if (record.value("state", std::string()) != next) {
      record["state"] = next;
      save_record(env, ref, record);
    }
    VmRuntimeState runtime;
    runtime.state = next;
    runtime.detail = Json{{"ref", ref}, {"hyperv_name", name}};
    return runtime;
  }

  void configure(const BackendEnv& env, const std::string& ref,
                 const Json& changes) override {
    Json record = load_record(env, ref);
    const std::string name = record.value("hyperv_name", std::string());
    const std::string current = mapped_state(state_from_vm(env, name));
    if (current != "off") {
      fail(ErrorCode::Conflict, "Power off the Hyper-V VM before configuring it",
           {{"ref", ref}, {"state", current}, {"hint", "vmbridge vm stop " + ref}});
    }
    bool need_set = false;
    int new_cpu = record.value("cpu", 0);
    int new_mem = record.value("mem_mb", 0);
    for (const auto& [key, value] : changes.items()) {
      if (key == "name" && value.is_string()) {
        record["name"] = value;
      } else if (key == "cpu" && value.is_number_integer()) {
        if (value.get<int>() <= 0) {
          fail(ErrorCode::InvalidArgument, "cpu must be positive",
               {{"cpu", value.get<int>()}});
        }
        new_cpu = value.get<int>();
        record["cpu"] = value;
        need_set = true;
      } else if (key == "mem_mb" && value.is_number_integer()) {
        if (value.get<int>() < 128) {
          fail(ErrorCode::InvalidArgument, "mem_mb must be at least 128",
               {{"mem_mb", value.get<int>()}});
        }
        new_mem = value.get<int>();
        record["mem_mb"] = value;
        need_set = true;
      } else if (key == "disk_gb" && value.is_number_integer()) {
        const int requested = value.get<int>();
        const int old = record.value("disk_gb", 0);
        if (requested <= 0) {
          fail(ErrorCode::InvalidArgument, "disk_gb must be positive",
               {{"disk_gb", requested}});
        }
        if (requested < old) {
          fail(ErrorCode::BackendUnsupported, "Hyper-V VHDX files can grow but not shrink",
               {{"current_gb", old}, {"requested_gb", requested}});
        }
        if (requested > old) {
          std::ostringstream body;
          body << "  Resize-VHD -Path " << ps_quote(record.value("disk_path", std::string()))
               << " -SizeBytes " << (static_cast<long long>(requested) * 1024LL * 1024LL * 1024LL)
               << " -ErrorAction Stop\n  @{ ok = $true } | ConvertTo-Json -Compress\n";
          run_hyperv(env, body.str(), 120000, "resize disk");
        }
        record["disk_gb"] = requested;
      } else if (key == "net" && value.is_string()) {
        const std::string net = value.get<std::string>() == "none" ? "none" : "nat";
        std::ostringstream body;
        body << "  $name = " << ps_quote(name) << "\n";
        if (net == "none") {
          body << "  Get-VMNetworkAdapter -VMName $name -ErrorAction SilentlyContinue | Remove-VMNetworkAdapter\n";
        } else {
          body << "  $sw = Get-VMSwitch -Name " << ps_quote("Default Switch")
               << " -ErrorAction Stop\n"
                  "  Get-VMNetworkAdapter -VMName $name -ErrorAction SilentlyContinue | Remove-VMNetworkAdapter\n"
                  "  Add-VMNetworkAdapter -VMName $name -SwitchName $sw.Name\n";
        }
        body << "  @{ ok = $true } | ConvertTo-Json -Compress\n";
        run_hyperv(env, body.str(), 60000, "configure network");
        record["net"] = net;
      } else {
        fail(ErrorCode::BackendUnsupported,
             "Hyper-V backend cannot change '" + key + "'",
             {{"backend", id()}, {"option", key}});
      }
    }
    if (need_set) {
      std::ostringstream body;
      body << "  Set-VM -Name " << ps_quote(name);
      if (new_cpu > 0) body << " -ProcessorCount " << new_cpu;
      if (new_mem > 0) {
        body << " -MemoryStartupBytes "
             << (static_cast<long long>(new_mem) * 1024LL * 1024LL);
      }
      body << " -ErrorAction Stop | Out-Null\n"
              "  @{ ok = $true } | ConvertTo-Json -Compress\n";
      run_hyperv(env, body.str(), 60000, "configure");
    }
    save_record(env, ref, record);
  }

  // -- snapshots (Hyper-V checkpoints) ------------------------------------
  SnapshotInfo snapshot_create(const BackendEnv& env, const std::string& ref,
                               const std::string& name,
                               const std::string& description) override {
    require_valid_snapshot_name(name);
    Json record = load_record(env, ref);
    const std::string hyperv_name = record.value("hyperv_name", std::string());
    const std::vector<SnapshotInfo> existing = hyperv_list_snapshots(env, record);
    if (find_hyperv_snapshot(existing, name) != nullptr) {
      fail(ErrorCode::AlreadyExists, "Checkpoint already exists: " + name,
           {{"name", name}, {"ref", ref}});
    }
    const std::string current = mapped_state(state_from_vm(env, hyperv_name));
    if (current == "saved") {
      fail(ErrorCode::Conflict,
           "A saved Hyper-V VM cannot take a checkpoint; start or stop it first",
           {{"ref", ref}, {"state", current}});
    }
    const std::string body =
        "  Checkpoint-VM -Name " + ps_quote(hyperv_name) + " -SnapshotName " +
        ps_quote(name) + " -ErrorAction Stop\n"
        "  @{ ok = $true } | ConvertTo-Json -Compress\n";
    run_hyperv(env, body, 180000, "snapshot create");

    Json metadata =
        record.contains("snapshots") && record["snapshots"].is_object()
            ? record["snapshots"]
            : Json::object();
    const std::string created_at = text::now_iso8601();
    metadata[name] = Json{{"description", description},
                          {"created_at", created_at},
                          {"state", current}};
    record["snapshots"] = metadata;
    save_record(env, ref, record);

    SnapshotInfo info;
    info.name = name;
    info.description = description;
    info.created_at = created_at;
    info.state = current;
    return info;
  }

  std::vector<SnapshotInfo> snapshot_list(const BackendEnv& env,
                                          const std::string& ref) override {
    const Json record = load_record(env, ref);
    return hyperv_list_snapshots(env, record);
  }

  SnapshotInfo snapshot_restore(const BackendEnv& env, const std::string& ref,
                                const std::string& name) override {
    require_valid_snapshot_name(name);
    const Json record = load_record(env, ref);
    const std::string hyperv_name = record.value("hyperv_name", std::string());
    const std::vector<SnapshotInfo> snapshots = hyperv_list_snapshots(env, record);
    const SnapshotInfo* found = find_hyperv_snapshot(snapshots, name);
    if (found == nullptr) {
      fail(ErrorCode::NotFound, "Checkpoint not found: " + name,
           {{"name", name}, {"ref", ref}});
    }
    const SnapshotInfo info = *found;
    const std::string body =
        "  Restore-VMSnapshot -Name " + ps_quote(name) + " -VMName " +
        ps_quote(hyperv_name) + " -Confirm:$false -ErrorAction Stop\n"
        "  @{ ok = $true; state = (Get-VM -Name " + ps_quote(hyperv_name) +
        ").State.ToString() } | ConvertTo-Json -Compress\n";
    run_hyperv(env, body, 300000, "snapshot restore");
    (void)state(env, ref);
    return info;
  }

  void snapshot_delete(const BackendEnv& env, const std::string& ref,
                       const std::string& name) override {
    require_valid_snapshot_name(name);
    Json record = load_record(env, ref);
    const std::string hyperv_name = record.value("hyperv_name", std::string());
    const std::vector<SnapshotInfo> snapshots = hyperv_list_snapshots(env, record);
    if (find_hyperv_snapshot(snapshots, name) == nullptr) {
      fail(ErrorCode::NotFound, "Checkpoint not found: " + name,
           {{"name", name}, {"ref", ref}});
    }
    const std::string body =
        "  Remove-VMSnapshot -VMName " + ps_quote(hyperv_name) + " -Name " +
        ps_quote(name) + " -Confirm:$false -ErrorAction Stop\n"
        "  @{ ok = $true } | ConvertTo-Json -Compress\n";
    run_hyperv(env, body, 180000, "snapshot delete");
    if (record.contains("snapshots") && record["snapshots"].is_object() &&
        record["snapshots"].contains(name)) {
      record["snapshots"].erase(name);
      save_record(env, ref, record);
    }
  }

  std::string create_child_disk(const BackendEnv& env,
                                const std::string& parent_path_utf8,
                                const std::string& child_path_utf8) override {
    if (is_remote_env(env)) {
      fail(ErrorCode::BackendUnsupported,
           "Remote Hyper-V nodes cannot create a local preset child disk; local VHDX "
           "presets are disabled while hyperv.endpoint is set",
           {{"backend", id()}, {"capability", "preset"}});
    }
    if (!std::filesystem::is_regular_file(path_from_utf8(parent_path_utf8))) {
      fail(ErrorCode::PresetIntegrityFailed,
           "Parent VHDX for the Hyper-V differencing disk is missing",
           {{"parent", parent_path_utf8}});
    }
    std::error_code ec;
    std::filesystem::create_directories(path_from_utf8(child_path_utf8).parent_path(), ec);
    const std::string body =
        "  New-VHD -Path " + ps_quote(absolute_utf8(path_from_utf8(child_path_utf8))) +
        " -ParentPath " + ps_quote(absolute_utf8(path_from_utf8(parent_path_utf8))) +
        " -ErrorAction Stop | Out-Null\n"
        "  @{ ok = $true } | ConvertTo-Json -Compress\n";
    run_hyperv(env, body, 120000, "create child disk");
    return child_path_utf8;
  }

  void export_disk(const BackendEnv& env, const std::string& ref,
                   const std::string& target_path_utf8) override {
    if (is_remote_env(env)) {
      fail(ErrorCode::BackendUnsupported,
           "Remote Hyper-V nodes cannot export a disk to a local preset file; local VHDX "
           "presets are disabled while hyperv.endpoint is set",
           {{"backend", id()}, {"capability", "preset"}});
    }
    const Json record = load_record(env, ref);
    const std::string disk = record.value("disk_path", std::string());
    std::error_code ec;
    std::filesystem::create_directories(path_from_utf8(target_path_utf8).parent_path(), ec);
    const std::string body =
        "  $src = " + ps_quote(disk) + "\n"
        "  $dst = " + ps_quote(absolute_utf8(path_from_utf8(target_path_utf8))) + "\n"
        "  if (Test-Path -LiteralPath $dst) { Remove-Item -LiteralPath $dst -Force }\n"
        "  $vhd = Get-VHD -Path $src -ErrorAction Stop\n"
        "  if ($vhd.ParentPath) { Merge-VHD -Path $src -DestinationPath $dst -Force -ErrorAction Stop }\n"
        "  else { Copy-Item -LiteralPath $src -Destination $dst -Force -ErrorAction Stop }\n"
        "  @{ ok = $true } | ConvertTo-Json -Compress\n";
    run_hyperv(env, body, 600000, "export disk");
  }

  rfb::ScreenFrame screenshot(const BackendEnv& env, const std::string& ref) override {
    const Json record = load_record(env, ref);
    const std::string hyperv_name = record.value("hyperv_name", std::string());
    if (hyperv_name.empty()) {
      fail(ErrorCode::BackendError, "Hyper-V VM record has no hyperv_name",
           {{"ref", ref}});
    }
    Json result;
    run_hyperv(env, hyperv::screenshot_script(hyperv_name), 120000, "screenshot",
               &result);
    if (!result.contains("width") || !result["width"].is_number_integer() ||
        !result.contains("height") || !result["height"].is_number_integer()) {
      fail(ErrorCode::BackendError,
           "Hyper-V screenshot response is missing its width or height",
           {{"ref", ref}, {"backend", id()}});
    }
    const long long width_value = result["width"].get<long long>();
    const long long height_value = result["height"].get<long long>();
    if (width_value <= 0 || height_value <= 0 || width_value > 65535 ||
        height_value > 65535) {
      fail(ErrorCode::BackendError, "Hyper-V screenshot returned invalid dimensions",
           {{"width", width_value}, {"height", height_value}});
    }
    const int width = static_cast<int>(width_value);
    const int height = static_cast<int>(height_value);
    if (!result.contains("data") || !result["data"].is_string()) {
      fail(ErrorCode::BackendError,
           "Hyper-V screenshot response has no base64 image data",
           {{"ref", ref}, {"width", width}, {"height", height}});
    }
    const std::string& encoded = result["data"].get_ref<const std::string&>();
    const std::optional<std::vector<std::uint8_t>> decoded =
        hyperv::base64_decode(encoded);
    if (!decoded.has_value()) {
      fail(ErrorCode::BackendError, "Hyper-V screenshot returned malformed base64 data",
           {{"width", width},
            {"height", height},
            {"base64_length", static_cast<unsigned long long>(encoded.size())}});
    }
    const std::size_t expected =
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 2;
    if (decoded->size() < expected) {
      fail(ErrorCode::BackendError, "Hyper-V screenshot RGB565 data is truncated",
           {{"width", width},
            {"height", height},
            {"expected_bytes", expected},
            {"actual_bytes", decoded->size()}});
    }
    rfb::ScreenFrame frame =
        hyperv::rgb565_to_bgra(decoded->data(), decoded->size(), width, height);
    if (!frame.valid()) {
      fail(ErrorCode::BackendError, "Hyper-V screenshot produced an invalid frame",
           {{"width", width}, {"height", height}});
    }
    return frame;
  }

  void send_input(const BackendEnv& env, const std::string& ref,
                  const InputEvent& event) override {
    const Json record = load_record(env, ref);
    const std::string hyperv_name = record.value("hyperv_name", std::string());
    if (hyperv_name.empty()) {
      fail(ErrorCode::BackendError, "Hyper-V VM record has no hyperv_name",
           {{"ref", ref}});
    }
    switch (event.kind) {
      case InputEvent::Kind::Text: {
        if (event.text.empty()) return;
        std::vector<hyperv::TextOperation> operations;
        std::string pending;
        auto flush_text = [&] {
          while (!pending.empty()) {
            const std::size_t take = std::min<std::size_t>(512, pending.size());
            hyperv::TextOperation operation;
            operation.kind = hyperv::TextOperation::Kind::Text;
            operation.text = pending.substr(0, take);
            operations.push_back(std::move(operation));
            pending.erase(0, take);
          }
        };
        auto add_key = [&](std::uint32_t virtual_key) {
          hyperv::TextOperation operation;
          operation.kind = hyperv::TextOperation::Kind::Key;
          operation.virtual_key = virtual_key;
          operations.push_back(std::move(operation));
        };
        for (std::size_t i = 0; i < event.text.size(); ++i) {
          const unsigned char c = static_cast<unsigned char>(event.text[i]);
          if (c == '\r') {
            flush_text();
            if (i + 1 < event.text.size() && event.text[i + 1] == '\n') ++i;
            add_key(0x0D);
          } else if (c == '\n') {
            flush_text();
            add_key(0x0D);
          } else if (c == '\t') {
            flush_text();
            add_key(0x09);
          } else if (c < 0x20 || c > 0x7E) {
            fail(ErrorCode::InvalidArgument,
                 "Hyper-V TypeText accepts printable ASCII text only; newlines are sent "
                 "as Enter and tabs as Tab",
                 {{"offset", static_cast<unsigned long long>(i)},
                  {"byte", static_cast<int>(c)}});
          } else {
            pending.push_back(static_cast<char>(c));
          }
        }
        flush_text();
        // TypeText is limited to 512 characters per call. Batch a few calls per
        // PowerShell process, but keep the script small because -EncodedCommand
        // inflates it on the command line (and remote mode nests a second copy).
        std::vector<hyperv::TextOperation> batch;
        for (const auto& operation : operations) {
          batch.push_back(operation);
          const std::string script = hyperv::text_batch_script(hyperv_name, batch);
          if (script.size() > 4096 && batch.size() > 1) {
            batch.pop_back();
            run_hyperv(env, hyperv::text_batch_script(hyperv_name, batch), 120000,
                       "text input");
            batch.clear();
            batch.push_back(operation);
          }
        }
        if (!batch.empty()) {
          run_hyperv(env, hyperv::text_batch_script(hyperv_name, batch), 120000,
                     "text input");
        }
        return;
      }
      case InputEvent::Kind::Key: {
        const std::optional<std::uint32_t> key =
            hyperv::virtual_key_for_name(event.key);
        if (!key.has_value()) {
          fail(ErrorCode::InvalidArgument, "Unknown Hyper-V key name: " + event.key,
               {{"key", event.key}, {"backend", id()}});
        }
        run_hyperv(env, hyperv::key_script(hyperv_name, *key), 60000, "key input");
        return;
      }
      case InputEvent::Kind::Combo: {
        const std::optional<rfb::ComboParts> parts = rfb::parse_combo(event.combo);
        if (!parts.has_value()) {
          fail(ErrorCode::InvalidArgument, "Invalid key combo: " + event.combo,
               {{"combo", event.combo}});
        }
        std::vector<std::uint32_t> keys;
        for (const auto& raw : parts->modifiers) {
          const std::optional<std::uint32_t> modifier =
              hyperv::virtual_key_for_name(raw);
          if (!modifier.has_value() || !hyperv::is_modifier_key(*modifier)) {
            fail(ErrorCode::InvalidArgument,
                 "Unknown modifier key in combo: " + raw,
                 {{"combo", event.combo}, {"modifier", raw}});
          }
          keys.push_back(*modifier);
        }
        const std::optional<std::uint32_t> target =
            hyperv::virtual_key_for_name(parts->key);
        if (!target.has_value()) {
          fail(ErrorCode::InvalidArgument,
               "Unknown key in combo: " + parts->key,
               {{"combo", event.combo}, {"key", parts->key}});
        }
        keys.push_back(*target);
        run_hyperv(env, hyperv::combo_script(hyperv_name, keys), 60000,
                   "key combo input");
        return;
      }
      case InputEvent::Kind::Move: {
        validate_pointer_coordinates(event.x, event.y);
        run_hyperv(env, hyperv::move_script(hyperv_name, event.x, event.y), 60000,
                   "mouse move");
        return;
      }
      case InputEvent::Kind::Click: {
        validate_pointer_coordinates(event.x, event.y);
        // Msvm_SyntheticMouse.ClickButton is 1-based. The documented order is
        // left=1, right=2, middle=3.
        int button_index = 0;
        switch (event.button) {
          case rfb::MouseButton::Left: button_index = 1; break;
          case rfb::MouseButton::Right: button_index = 2; break;
          case rfb::MouseButton::Middle: button_index = 3; break;
        }
        if (button_index == 0) {
          fail(ErrorCode::InvalidArgument, "Unsupported mouse button",
               {{"button", static_cast<int>(event.button)}});
        }
        run_hyperv(env,
                   hyperv::click_script(hyperv_name, event.x, event.y, button_index,
                                        event.double_click),
                   60000, "mouse click");
        return;
      }
      case InputEvent::Kind::Wheel: {
        validate_pointer_coordinates(event.x, event.y);
        const int steps = event.dy != 0 ? event.dy : event.dx;
        if (steps == 0) return;
        // RFB wheel steps are positive upward. Windows accepts +120 per notch for
        // an upward wheel movement, and Hyper-V's SetScrollPosition takes the same
        // relative delta (Msvm_SyntheticMouse.ScrollPosition is measured in ticks).
        const long long delta = static_cast<long long>(steps) * 120LL;
        if (delta < std::numeric_limits<std::int32_t>::min() ||
            delta > std::numeric_limits<std::int32_t>::max()) {
          fail(ErrorCode::InvalidArgument,
               "Wheel step count is out of range for Hyper-V",
               {{"steps", steps}});
        }
        run_hyperv(env,
                   hyperv::wheel_script(hyperv_name, event.x, event.y,
                                        static_cast<int>(delta)),
                   60000, "mouse wheel");
        return;
      }
    }
    fail(ErrorCode::InvalidArgument, "Unsupported Hyper-V input event",
         {{"backend", id()}});
  }

  Json connect_info(const BackendEnv& env, const std::string& ref) override {
    const Json record = load_record(env, ref);
    const std::string name = record.value("hyperv_name", std::string());
    const std::string endpoint =
        env.store != nullptr ? env.store->meta_get("hyperv.endpoint") : std::string();
    Json out = Json::object();
    out["kind"] = "vmconnect";
    out["address"] = name;
    out["host"] = endpoint.empty() ? std::string("localhost") : endpoint;
    out["one_time_credential"] = Json(nullptr);
    out["expires_at"] = Json(nullptr);
    out["note"] = "Run `vmconnect.exe " + out["host"].get<std::string>() + " " + name +
                  "` (or use the Hyper-V Manager console).";
    return out;
  }
};

}  // namespace

std::unique_ptr<Backend> make_hyperv_backend() {
  return std::make_unique<HyperVBackend>();
}

}  // namespace vmb
