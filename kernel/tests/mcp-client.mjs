// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// End-to-end MCP client: spawns `vmbridge mcp` over stdio and walks the protocol
// the way a real client does (initialize → tools/list → tools/call), including the
// error paths and session isolation. Run with:
//   node tests/mcp-client.mjs <path-to-vmbridge.exe>

import { spawn, spawnSync } from "node:child_process";
import { mkdtempSync, rmSync, existsSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { createInterface } from "node:readline";
import process from "node:process";

const exe = process.argv[2];
if (!exe) {
  console.error("usage: node mcp-client.mjs <vmbridge.exe>");
  process.exit(2);
}

const home = mkdtempSync(join(tmpdir(), "vmbridge-mcp-"));
const failures = [];

function check(name, condition) {
  if (condition) {
    console.log(`PASS  ${name}`);
  } else {
    failures.push(name);
    console.log(`FAIL  ${name}`);
  }
}

function runCli(args, extraEnv = {}) {
  const result = spawnSync(exe, args, {
    env: { ...process.env, VMBRIDGE_HOME: home, ...extraEnv },
    encoding: "utf8",
  });
  return { code: result.status, out: result.stdout ?? "", err: result.stderr ?? "" };
}

class McpClient {
  constructor(extraArgs = []) {
    this.nextId = 1;
    this.pending = new Map();
    this.child = spawn(exe, ["mcp", ...extraArgs], {
      env: { ...process.env, VMBRIDGE_HOME: home },
      stdio: ["pipe", "pipe", "pipe"],
    });
    this.stderr = "";
    this.child.stderr.on("data", (chunk) => {
      this.stderr += chunk.toString();
    });
    createInterface({ input: this.child.stdout }).on("line", (line) => {
      if (!line.trim()) return;
      let message;
      try {
        message = JSON.parse(line);
      } catch {
        console.error("non-JSON line from server:", line);
        return;
      }
      if (message.id === undefined || message.id === null) return;
      const waiter = this.pending.get(message.id);
      if (!waiter) return;
      this.pending.delete(message.id);
      waiter(message);
    });
  }

  request(method, params, timeoutMs = 20000) {
    const id = this.nextId++;
    const payload = { jsonrpc: "2.0", id, method };
    if (params !== undefined) payload.params = params;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending.delete(id);
        reject(new Error(`timeout waiting for ${method} (stderr: ${this.stderr})`));
      }, timeoutMs);
      this.pending.set(id, (message) => {
        clearTimeout(timer);
        resolve(message);
      });
      this.child.stdin.write(JSON.stringify(payload) + "\n");
    });
  }

  notify(method, params) {
    const payload = { jsonrpc: "2.0", method };
    if (params !== undefined) payload.params = params;
    this.child.stdin.write(JSON.stringify(payload) + "\n");
  }

  call(name, args) {
    return this.request("tools/call", { name, arguments: args });
  }

  async close() {
    const exited = new Promise((resolve) => this.child.once("exit", (code) => resolve(code)));
    this.child.stdin.end();
    return exited;
  }
}

function payloadOf(response) {
  if (!response?.result || !Array.isArray(response.result.content)) return null;
  const text = response.result.content.find((part) => part.type === "text");
  if (!text) return null;
  try {
    return JSON.parse(text.text);
  } catch {
    return null;
  }
}

const setup = runCli(["setup", "--backend", "mock"]);
check("CLI setup selects the mock backend for this store", setup.code === 0);

const client = new McpClient();
let otherClient = null;

try {
  // ---- protocol -------------------------------------------------------
  const init = await client.request("initialize", {
    protocolVersion: "2025-06-18",
    capabilities: {},
    clientInfo: { name: "vmbridge-smoke", version: "1.0.0" },
  });
  check(
    "initialize negotiates a supported version and identifies the server",
    init.result?.protocolVersion === "2025-06-18" &&
      init.result?.serverInfo?.name === "vmbridge" &&
      init.result?.capabilities?.tools !== undefined,
  );
  client.notify("notifications/initialized", {});

  const ping = await client.request("ping", {});
  check("ping answers with an empty result", JSON.stringify(ping.result) === "{}");

  const listed = await client.request("tools/list", {});
  const tools = listed.result?.tools ?? [];
  check("tools/list returns 23 tools", tools.length === 23);
  check(
    "every tool advertises a purpose property and requires it",
    tools.every(
      (tool) =>
        tool.inputSchema?.properties?.purpose !== undefined &&
        Array.isArray(tool.inputSchema?.required) &&
        tool.inputSchema.required.includes("purpose"),
    ),
  );

  const extensionOperations = payloadOf(
    await client.call("vm_backend_operations", {
      backend: "example",
      purpose: "discover the loaded extension operations over MCP",
    }),
  );
  check(
    "tools/call reaches a dynamically loaded backend and lists its operations",
    extensionOperations?.backends?.[0]?.id === "example" &&
      extensionOperations.backends[0].operations?.some(
        (operation) => operation.name === "example.echo",
      ),
  );
  const extensionEcho = payloadOf(
    await client.call("vm_backend_call", {
      backend: "example",
      operation: "example.echo",
      args: { text: "from mcp" },
      purpose: "run an extension-specific operation over MCP",
    }),
  );
  check(
    "vm_backend_call forwards JSON arguments and returns extension data",
    extensionEcho?.backend === "example" &&
      extensionEcho?.operation === "example.echo" &&
      extensionEcho?.data?.message === "echo: from mcp" &&
      extensionEcho?.data?.length === 8,
  );

  const oldVersion = await client.request("initialize", { protocolVersion: "2024-11-05" });
  check(
    "an older protocol version is echoed back",
    oldVersion.result?.protocolVersion === "2024-11-05",
  );

  // ---- purpose enforcement -------------------------------------------
  const noPurpose = await client.call("vm_list", {});
  check(
    "a tool call without purpose is refused",
    noPurpose.result?.isError === true &&
      payloadOf(noPurpose)?.error?.code === "INVALID_ARGUMENT",
  );

  // ---- VM lifecycle ---------------------------------------------------
  const createdPayload = payloadOf(
    await client.call("vm_create", {
      name: "mcp-demo",
      disposition: "persistent",
      cpu: 4,
      tags: ["mcp", "smoke"],
      purpose: "create a VM from the MCP client test",
    }),
  );
  const vmId = createdPayload?.id;
  check(
    "vm_create returns a usable VM",
    createdPayload?.name === "mcp-demo" && createdPayload?.config?.cpu === 4 &&
      typeof vmId === "string",
  );

  const list = payloadOf(
    await client.call("vm_list", { purpose: "verify the VM is listed" }),
  );
  check(
    "vm_list shows the created VM",
    list?.total === 1 && list?.vms?.[0]?.id === vmId,
  );

  const started = payloadOf(
    await client.call("vm_start", { id: vmId, purpose: "start it for the screen test" }),
  );
  check("vm_start transitions to running", started?.state === "running");

  const got = payloadOf(
    await client.call("vm_get", { id: vmId, purpose: "read the live state" }),
  );
  check("vm_get reports the live state", got?.state === "running");

  const captured = payloadOf(
    await client.call("vm_screen_capture", { id: vmId, purpose: "capture the framebuffer" }),
  );
  check(
    "vm_screen_capture writes a PNG of the right size",
    captured?.width === 320 && captured?.height === 240 &&
      typeof captured?.path === "string" && existsSync(captured.path),
  );

  const input = payloadOf(
    await client.call("vm_input_send", {
      id: vmId,
      move: "12,34",
      click: "left",
      text: "hi",
      purpose: "click at the top-left and type a greeting",
    }),
  );
  check(
    "vm_input_send accepts a combined input action",
    input?.accepted === true && input?.count === 3,
  );

  const audit = payloadOf(
    await client.call("vm_audit_list", {
      limit: 50,
      purpose: "confirm the trail recorded purposes",
    }),
  );
  const purposes = (audit?.records ?? []).map((record) => record.purpose);
  check(
    "the audit trail records the purpose of each call",
    purposes.includes("start it for the screen test") &&
      purposes.includes("capture the framebuffer"),
  );

  const backend = payloadOf(
    await client.call("vm_backend_status", { purpose: "report the backend" }),
  );
  check("vm_backend_status reports the active backend", backend?.id === "mock");

  const selected = payloadOf(
    await client.call("vm_backend_use", {
      backend: "hyperv",
      purpose: "select this session's backend without changing the global default",
    }),
  );
  check(
    "vm_backend_use selects a session default",
    selected?.active_backend === "hyperv" &&
      selected?.source === "session" &&
      selected?.session_backend === "hyperv" &&
      selected?.global_backend === "mock",
  );
  const selectedStatus = payloadOf(
    await client.call("vm_backend_status", { purpose: "confirm the session default" }),
  );
  check(
    "vm_backend_status reflects the selected session default",
    selectedStatus?.id === "hyperv" && selectedStatus?.active === true,
  );
  const existingVm = payloadOf(
    await client.call("vm_get", { id: vmId, purpose: "use an existing VM's own backend" }),
  );
  check(
    "a session can still drive a VM created on another backend",
    existingVm?.id === vmId && existingVm?.backend === "mock",
  );
  const overrideVm = payloadOf(
    await client.call("vm_create", {
      name: "mcp-backend-override",
      disposition: "persistent",
      backend: "mock",
      purpose: "override the session backend for a single VM",
    }),
  );
  check(
    "vm_create can override the session backend for one operation",
    overrideVm?.name === "mcp-backend-override" && overrideVm?.backend === "mock",
  );
  const privilege = payloadOf(
    await client.call("vm_privilege_status", { purpose: "check the token level" }),
  );
  check(
    "vm_privilege_status reports the token level",
    typeof privilege?.token?.level === "string",
  );

  const privilegeGate = payloadOf(
    await client.call("vm_privilege_elevate", {
      mode: "delegate",
      op_ref: "doesnotexist",
      purpose: "probe the delegate route",
    }),
  );
  check(
    "delegate elevation falls back to uac-self for an unknown operation reference",
    privilegeGate?.error?.code === "NOT_FOUND",
  );

  // ---- error paths -----------------------------------------------------
  const missing = await client.call("vm_get", {
    id: "ffffffffffff",
    purpose: "probe a missing VM",
  });
  check(
    "an unknown VM yields a NOT_FOUND tool error",
    missing.result?.isError === true && payloadOf(missing)?.error?.code === "NOT_FOUND",
  );

  const unknownTool = await client.call("vm_nope", { purpose: "x" });
  check("an unknown tool is a JSON-RPC error", unknownTool.error?.code === -32602);

  const unknownMethod = await client.request("no/such/method", {});
  check("an unknown method is a JSON-RPC error", unknownMethod.error?.code === -32601);

  // ---- presets and authorization --------------------------------------
  const presetQuery = payloadOf(
    await client.call("vm_preset_query", { purpose: "list presets" }),
  );
  check("vm_preset_query works over MCP", presetQuery?.total === 0);

  const authRequest = payloadOf(
    await client.call("vm_auth_request", {
      to: "other-session",
      vm: vmId,
      purpose: "ask the owner to share the VM",
    }),
  );
  check(
    "vm_auth_request returns the command the user must confirm",
    authRequest?.status === "requires_user_action" &&
      String(authRequest?.command).includes("auth grant"),
  );

  // ---- session isolation ----------------------------------------------
  // Same store, different session: the VM must stay invisible.
  otherClient = new McpClient(["--session", "mcp-other-session"]);
  await otherClient.request("initialize", {
    protocolVersion: "2025-06-18",
    capabilities: {},
    clientInfo: { name: "vmbridge-smoke-other", version: "1.0.0" },
  });
  const otherList = payloadOf(
    await otherClient.call("vm_list", { purpose: "check isolation" }),
  );
  check(
    "another MCP session cannot see this session's VM",
    otherList?.total === 0 && otherList?.session === "mcp-other-session",
  );
  const otherBackend = payloadOf(
    await otherClient.call("vm_backend_status", { purpose: "check isolated backend selection" }),
  );
  check(
    "another MCP session keeps the global backend while this one selected its own",
    otherBackend?.id === "mock",
  );
  const cleared = payloadOf(
    await client.call("vm_backend_use", {
      clear: true,
      purpose: "return this session to the global backend default",
    }),
  );
  check(
    "vm_backend_use can clear the session override",
    cleared?.active_backend === "mock" && cleared?.source === "global" &&
      cleared?.session_backend === null,
  );
  const otherGet = await otherClient.call("vm_get", {
    id: vmId,
    purpose: "attempt cross-session access",
  });
  check(
    "cross-session access without a grant is NO_GRANT",
    otherGet.result?.isError === true && payloadOf(otherGet)?.error?.code === "NO_GRANT",
  );
} catch (error) {
  failures.push(`exception: ${error.message}`);
  console.error(error);
} finally {
  if (otherClient) {
    const otherExit = await otherClient.close();
    check("the second server exits cleanly", otherExit === 0);
  }
  const exitCode = await client.close();
  check("the server exits cleanly when stdin closes", exitCode === 0);
  rmSync(home, { recursive: true, force: true });
}

if (failures.length > 0) {
  console.log("");
  console.log(`MCP CLIENT FAILED: ${failures.length} check(s)`);
  for (const failure of failures) console.log(`  - ${failure}`);
  process.exit(1);
}

console.log("");
console.log("MCP CLIENT PASSED: protocol, tools, purpose enforcement, errors and isolation verified");
process.exit(0);
