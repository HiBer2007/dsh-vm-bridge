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
node --test plugin/test/host.test.mjs
```

Covers the tool table, the drift check against the kernel's MCP catalog, the
projection fold, argument translation, a real tool call through the mock backend,
and the command/route registrations.
