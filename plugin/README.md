# VM bridge (DSH plugin)

Host and client halves of `dsh-vm-bridge`: the harness side of the `vmbridge`
kernel in the repository root. See the repository [PLAN.md](../PLAN.md) for the
design contract.

## What this row does

* **20 session-scoped tools** (`vm_create` … `vm_privilege_elevate`). Every call
  carries a mandatory `purpose`, which the UI shows and the audit trail keeps.
* **`vmBridge` session projection** folding this session's VM tool activity, so
  the sidebar can show what the agent is doing without extra round trips.
* **`/vm-bridge/*` routes** for the management pages: state, PNG screenshots and
  UI actions. They require the authenticated browser session; a tool call cannot
  use them.
* **Sandbox janitor**: a periodic sweep that destroys expired sandboxes even when
  no VM command runs.
* **`delegate` elevation**: replays a refused command through the harness shell,
  which the execution-privilege selector can run elevated.

All VM logic stays in the kernel. This row only translates tool calls into kernel
commands, so the CLI, the MCP server and the plugin cannot drift apart — a test
compares this row's tool table against the kernel's own catalog.

`vm_create` accepts an optional `extra` object of backend-specific key/value
options (for example `{ "guest_os": "windows11-64", "vhv": true }` for VMware,
`{ "ostype": "Windows11_64" }` for VirtualBox, `{ "gen2": true }` for Hyper-V, or
`{ "node": "pve1", "storage": "local-lvm" }` for PVE). The row flattens each entry
to the kernel's `--extra key=value` / `--extra key` flags. Capability differences
(for example VirtualBox keyboard-only input or Hyper-V without screen capture)
are reported by the kernel and shown in the backend page rather than hidden.

## Configuration

The row accepts (all optional):

| Key | Default | Meaning |
|---|---|---|
| `kernelPath` | `bin/vmbridge.exe`, then `../kernel/build/vmbridge.exe` | The kernel executable |
| `configDir` | the kernel default (`%LOCALAPPDATA%\vmbridge`) | Where the kernel keeps state and images |
| `janitorIntervalMs` | `300000` | Expiry sweep period; `0` disables it |
| `httpRoutes` | `true` | Serve `/vm-bridge/*` |

## Requirements

* Windows. The kernel is a native executable.
* The `vmbridge` kernel binary. Build it with `cmake --build kernel/build` (see
  `kernel/README.md`), or ship it under `plugin/bin/`.
* Hyper-V, VMware, VirtualBox, QEMU or PVE for real VMs; the `mock` backend works
  without any hypervisor for trying the plugin out.

## Verification

```
VMBRIDGE_KERNEL=<path-to-vmbridge.exe> node --test plugin/test/host.test.mjs
```

Covers the tool table, the drift check against the kernel's MCP catalog, the
projection fold, argument translation, a real tool call through the mock backend,
and the command/route registrations.
