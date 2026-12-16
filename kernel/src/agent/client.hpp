// SPDX-License-Identifier: LicenseRef-OIHS-1.2
// Copyright (C) 2026 HiBer2007
//
// Host-side client for the M8 vmbr-agent HTTP service. The shared RFB/VNC
// transports remain the default; a configured agent is preferred for screen
// capture and input because it runs inside the guest and can see the real
// desktop.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "core/backends.hpp"
#include "rfb/frame.hpp"
#include "util/json.hpp"

namespace vmb {
struct Paths;
class Store;
struct VmRecord;
}

namespace vmb::agent_client {

struct Config {
  std::string base_url;
  std::string token;
};

// Resolve the per-VM agent URL (`vm.config.extra.guest_agent`), with the
// `guest_agent.endpoint` meta value as a fallback. The token comes from the
// DPAPI credential `guest_agent.token` or VMBRIDGE_AGENT_TOKEN.
std::optional<Config> resolve(const Store& store, const Paths& paths, const VmRecord& vm);

rfb::ScreenFrame screenshot(const Config& config);
void send_input(const Config& config, const InputEvent& event);
Json info(const Config& config);
Json exec(const Config& config, const std::string& command,
          const std::vector<std::string>& args, const std::string& cwd, int timeout_ms);
Json upload(const Config& config, const std::string& guest_path, const std::string& bytes,
            bool overwrite);
std::string download(const Config& config, const std::string& guest_path);

}  // namespace vmb::agent_client
