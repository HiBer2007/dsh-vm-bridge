// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// MCP stdio server: newline-delimited JSON-RPC 2.0 on stdin/stdout. Implemented
// inside the kernel so a single binary serves CLI, MCP and (later) the DSH plugin.

#include "mcp/server.hpp"

#include <windows.h>

#include <string>
#include <vector>

#include "cli/dispatch.hpp"
#include "core/context.hpp"
#include "mcp/tools.hpp"
#include "util/error.hpp"
#include "util/json.hpp"
#include "util/text.hpp"

#ifndef VMBRIDGE_VERSION
#define VMBRIDGE_VERSION "0.1.0"
#endif

namespace vmb {
namespace mcp {

namespace {

constexpr const char* kServerName = "vmbridge";

std::string tool_error_payload(const Error& error) {
  Json payload = Json::object();
  payload["ok"] = false;
  Json detail = Json::object();
  detail["code"] = error_code_name(error.code());
  detail["message"] = error.what();
  for (const auto& [key, value] : error.extra().items()) {
    if (detail.contains(key)) continue;
    detail[key] = value;
  }
  payload["error"] = std::move(detail);
  return payload.dump();
}

Json rpc_result(const Json& id, Json result) {
  Json message = Json::object();
  message["jsonrpc"] = "2.0";
  message["id"] = id;
  message["result"] = std::move(result);
  return message;
}

Json rpc_error(const Json& id, int code, const std::string& message) {
  Json error = Json::object();
  error["code"] = code;
  error["message"] = message;
  Json envelope = Json::object();
  envelope["jsonrpc"] = "2.0";
  envelope["id"] = id;
  envelope["error"] = std::move(error);
  return envelope;
}

std::string negotiate_version(const std::string& requested) {
  const auto& supported = supported_protocol_versions();
  for (const auto& version : supported) {
    if (version == requested) return version;
  }
  // Unknown (probably newer) request: answer with our newest supported version,
  // which is what the specification requires.
  return supported.empty() ? std::string("2025-06-18") : supported.front();
}

Json tool_descriptor(const ToolSpec& tool) {
  Json descriptor = Json::object();
  descriptor["name"] = tool.name;
  descriptor["description"] = tool.description;
  descriptor["inputSchema"] = tool.input_schema;
  return descriptor;
}

class Channel {
 public:
  Channel() {
    input_ = ::GetStdHandle(STD_INPUT_HANDLE);
    output_ = ::GetStdHandle(STD_OUTPUT_HANDLE);
  }

  // Reads until EOF, invoking `on_line` for every complete message.
  template <typename Handler>
  void pump(Handler on_line) {
    std::string pending;
    std::vector<char> buffer(64 * 1024);
    for (;;) {
      DWORD read = 0;
      if (::ReadFile(input_, buffer.data(), static_cast<DWORD>(buffer.size()), &read,
                     nullptr) == 0) {
        break;
      }
      if (read == 0) break;
      pending.append(buffer.data(), read);

      std::size_t newline = 0;
      while ((newline = pending.find('\n')) != std::string::npos) {
        std::string line = pending.substr(0, newline);
        pending.erase(0, newline + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        on_line(line);
      }
    }
    // A final message without a trailing newline still counts.
    if (!pending.empty()) {
      if (!pending.empty() && pending.back() == '\r') pending.pop_back();
      on_line(pending);
    }
  }

  void write(const Json& message) {
    std::string text = message.dump();
    text.push_back('\n');
    DWORD written = 0;
    ::WriteFile(output_, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
  }

  void log(const std::string& line) {
    const std::string text = "[vmbridge mcp] " + line + "\n";
    DWORD written = 0;
    ::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), text.data(),
                static_cast<DWORD>(text.size()), &written, nullptr);
  }

 private:
  HANDLE input_ = nullptr;
  HANDLE output_ = nullptr;
};

}  // namespace

int serve(Context& ctx) {
  Channel channel;
  channel.log("listening on stdio (session " + ctx.session + ")");

  channel.pump([&](const std::string& line) {
    Json request;
    try {
      request = Json::parse(line);
    } catch (const std::exception&) {
      channel.write(rpc_error(Json(nullptr), -32700, "Parse error"));
      return;
    }
    if (!request.is_object()) {
      channel.write(rpc_error(Json(nullptr), -32600, "Invalid request"));
      return;
    }

    const bool has_id = request.contains("id") && !request["id"].is_null();
    const Json id = has_id ? request["id"] : Json(nullptr);
    const std::string method = request.value("method", std::string());
    const Json params = request.value("params", Json::object());

    // Notifications never receive a response.
    if (!has_id) {
      return;
    }

    if (method == "initialize") {
      const std::string requested = params.value("protocolVersion", std::string());
      Json result = Json::object();
      result["protocolVersion"] = negotiate_version(requested);
      result["capabilities"] = Json{{"tools", Json{{"listChanged", false}}}};
      result["serverInfo"] = Json{{"name", kServerName}, {"version", VMBRIDGE_VERSION}};
      result["instructions"] =
          "Every tool call must carry `purpose`. VMs are scoped to this session; other "
          "sessions' VMs stay hidden unless granted.";
      channel.write(rpc_result(id, std::move(result)));
      return;
    }

    if (method == "ping") {
      channel.write(rpc_result(id, Json::object()));
      return;
    }

    if (method == "tools/list") {
      Json tools = Json::array();
      for (const auto& tool : catalog()) tools.push_back(tool_descriptor(tool));
      channel.write(rpc_result(id, Json{{"tools", std::move(tools)}}));
      return;
    }

    if (method == "tools/call") {
      const std::string name = params.value("name", std::string());
      const Json arguments = params.contains("arguments") && params["arguments"].is_object()
                                 ? params["arguments"]
                                 : Json::object();
      const ToolSpec* tool = find_tool(name);
      if (tool == nullptr) {
        channel.write(rpc_error(id, -32602, "Unknown tool: " + name));
        return;
      }

      Json content = Json::array();
      try {
        require_purpose(arguments);
        const Json payload = tool->execute(ctx, arguments);
        content.push_back(Json{{"type", "text"}, {"text", payload.dump()}});
        channel.write(
            rpc_result(id, Json{{"content", std::move(content)}, {"isError", false}}));
      } catch (const Error& error) {
        content.push_back(Json{{"type", "text"}, {"text", tool_error_payload(error)}});
        channel.write(
            rpc_result(id, Json{{"content", std::move(content)}, {"isError", true}}));
      } catch (const std::exception& error) {
        content.push_back(
            Json{{"type", "text"},
                 {"text", Json{{"ok", false},
                               {"error", Json{{"code", "INTERNAL"},
                                              {"message", error.what()}}}}
                              .dump()}});
        channel.write(
            rpc_result(id, Json{{"content", std::move(content)}, {"isError", true}}));
      }
      return;
    }

    // Discovery surfaces a client may probe even though this server offers none.
    if (method == "resources/list") {
      channel.write(rpc_result(id, Json{{"resources", Json::array()}}));
      return;
    }
    if (method == "prompts/list") {
      channel.write(rpc_result(id, Json{{"prompts", Json::array()}}));
      return;
    }

    channel.write(rpc_error(id, -32601, "Method not found: " + method));
  });

  channel.log("stdin closed, shutting down");
  return 0;
}

}  // namespace mcp
}  // namespace vmb
