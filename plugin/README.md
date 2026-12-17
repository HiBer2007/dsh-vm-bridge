# VM bridge (DSH plugin)

Host and client halves of `dsh-vm-bridge`: the harness side of the `vmbridge`
kernel in the repository root. See the repository [PLAN.md](../PLAN.md) for the
design contract.

## What this row does

* **23 session-scoped tools** (`vm_create` … `vm_privilege_elevate`). Every call
  carries a mandatory `purpose`, which the UI shows and the audit trail keeps.
* **`vmBridge` session projection** folding this session's VM tool activity, so
  the sidebar can show what the agent is doing without extra round trips.
* **`/vm-bridge/*` routes** for the management pages and session consoles: state
  (including a compact session-only projection), PNG screenshots, UI actions,
  input and backend setup/selection. They require the authenticated browser
  session; a tool call cannot use them.
* **Sandbox janitor**: a periodic sweep that destroys expired sandboxes even when
  no VM command runs.
* **`delegate` elevation**: replays a refused command through the harness shell,
  which the execution-privilege selector can run elevated.
* **Always-on system prompt**: the Host unconditionally registers the global
  `vm-bridge:sandbox-first` section, so every agent is told to prefer sandboxes
  and virtual machines for testing and debugging. It is a hard dependency of the
  row (`systemPrompt` is in `inject`) and has no configuration switch; the
  section stays active if VM tools are restricted.

All VM logic stays in the kernel. This row only translates tool calls into kernel
commands, so the CLI, the MCP server and the plugin cannot drift apart — a test
compares this row's tool table against the kernel's own catalog.

`vm_create` accepts an optional `extra` object of backend-specific key/value
options (for example `{ "guest_os": "windows11-64", "vhv": true }` for VMware,
`{ "ostype": "Windows11_64" }` for VirtualBox, `{ "gen2": true }` for Hyper-V, or
`{ "node": "pve1", "storage": "local-lvm" }` for PVE). The row flattens each entry
to the kernel's `--extra key=value` / `--extra key` flags. Capability differences
(for example VirtualBox keyboard-only input until its VNC extension pack is
detected, or a Windows Sandbox without screen capture) are reported by the
kernel and shown in the backend page rather than hidden.

Backend extensions use two generic session-scoped tools instead of growing this
table per vendor: `vm_backend_operations` lists the extra operations (and JSON
schemas) a loaded native backend advertises, and `vm_backend_call` runs one.
The Host passes both through the same `vmbridge backend operations/call` CLI
command, so the kernel enforces availability, privileges and audit. See
`kernel/docs/ARCHITECTURE.md` for the C ABI.

## Backend setup in the UI

The **Backend** tab keeps the read-only capability matrix and backend list, and
adds a setup wizard. Choose a backend from the list (availability, capabilities
and the kernel's reason are shown for each), fill the fields the backend needs,
and save:

* Proxmox VE: `endpoint`, API `token`, `node`, `storage`, `import-storage`
  (Import-content storage for local preset uploads), `bridge`, `insecure`;
* Hyper-V: optional `endpoint`;
* QEMU / VMware / VirtualBox: optional `endpoint`;
* other backends (for example `mock` or `windows-sandbox`): no remote fields.

Saving posts JSON to the authenticated `POST /vm-bridge/backend/setup` route:
`{ "backend": "<id>", "endpoint": "...", "token": "...", "node": "...",
"storage": "...", "import-storage": "...", "bridge": "...", "insecure": false }` (all fields except
`backend` are optional, and empty fields keep the current setting). The Host
translates this into `vmbridge setup --backend <id> ...`, rejects malformed
input before invoking the kernel, and returns `{ "ok": true, "data": ... }` or
`{ "ok": false, "error": { "code": "...", "message": "..." } }`. On success the
panel refreshes `/vm-bridge/state`; kernel failures show the kernel's error code
and message. The token input is password-style, never echoes an existing token,
is held only in the password DOM input until submit, and is cleared after the
request. The Host forwards the token to the kernel only through `--token` (the
kernel stores it in its credential store), strips `command` fields from errors
and redacts the token from every response; it is never included in page state,
logs or returned data. The equivalent kernel CLI command
`vmbridge setup --backend <id>` still works.

## Session-level GUIs

Four DSH seats share one session-scoped store (`createVmStore`), so they always
reflect the same backend choice and the same visible machines:

* **Big session view** — a `conversation.view` tab labelled “虚拟机” / “Virtual
  machines” (order 20). It lists only machines this Session may see, shows the
  selected machine on a large live screen, and provides start/pause/resume/stop/
  shutdown/capture/delete plus a text-and-key composer. Clicking the screen maps
  the letterboxed image back to guest pixels and sends pointer input through the
  same authenticated Host route as AI tool calls. Input capability and backend
  availability are checked before the controls are enabled.
* **Right sidebar status tab** — a registered `sidebar.right.pane.tab` kind with
  a small live preview, total/running counts, machine chips, quick power actions
  and the same per-session backend selector.
* **Header utility** — a compact `running/total` button
  (`conversation.session.header.utilities`, order 33) that opens the right
  sidebar status tab.
* **Environment monitor rows** — three compact rows in the built-in Environment
  popover (`conversation.session.panel.environment.row`, orders 50–52): total
  machines, running machines and the effective session backend. Clicking a row
  opens the right sidebar tab; none of them replaces a shipped row.

The session store polls the compact state projection every five seconds while a
session seat is mounted and stops when the last one unmounts. The older
management panel keeps its full state response (all VMs, presets, grants and
audit). Screens use the existing authenticated screenshot WebSocket for running
machines, with the HTTP screenshot route as fallback.

## Per-session and per-operation backends

The backend precedence is: explicit operation override (`--backend` on VM
creation, or the `backend` argument of the `vm_create` tool) → the Session's
choice (`vm_backend_use` / `vmbridge backend use`) → the global active backend
→ the built-in default. The Session choice is stored in kernel state, not in
the browser, so CLI, MCP and plugin tools in the same Session agree on it while
another Session can keep a different default. `vm_backend_use` accepts `backend`
or `clear`; the right sidebar and big view show whether the effective backend
comes from this Session or from the global default, and offer “follow global
default” to clear the override. Existing VMs keep their own recorded backend and
remain operable after the default changes.

## Live preview

The monitor page upgrades to `GET /vm-bridge/screenshot/stream?vm=<id>&session=<owner>`
with `Upgrade: websocket` for a running, screen-capable VM. The authenticated
Host route pushes one binary PNG frame per WebSocket message over
`plugin/screenshot-stream.js` (dependency-free RFC 6455 framing) and keeps the
existing authenticated `/vm-bridge/screenshot` image route as the fallback while
connecting or when a stream error is reported. The connection is cookie-gated
through the same browser-session check as the HTTP routes; the kernel still
performs the per-VM scope check, privilege gate and capture. `frameCount` is
deliberately not exposed by the state route, so the stream never widens the
capability surface.

## Virtual pointer feedback

Borrowing the visual feedback model of DSH's Computer Use animations, the
monitor page shows a click-through virtual pointer over a VM preview after a
successful `vm_input_send` containing `move`, `click` or `wheel`. It is a hint
only: every input still goes through the existing kernel/backend/guest-agent
path. Like one DSH CUA target window, one VM preview has one pointer; the
calling Session is an `owner` of that pointer. Several Sessions can keep the
same VM's pointer visible, new actions move it and reset the 30-second stay,
and `turn/end` / `agent/disposed` release only that owner. `GET
/vm-bridge/state` returns the active `pointer_feedback` snapshot and the
existing screenshot WebSocket also pushes `{ "ok": true, "type": "pointer",
"vm": "...", "pointer": ... }` text control messages. The client maps guest
pixel coordinates through the letterboxed `object-fit: contain` thumbnail and
renders a small pointer with click/wheel ripple feedback.

This is not multi-pointer input: DSH CUA's own Windows provider injects input
through one system pointer (`SendInput` or window messages), and the DSH
animations maintain one `FeedbackPointer` per target window with a set of
owner Session ids. True simultaneous independent pointers would need guest
Windows touch/pointer injection or separate desktops and are explicitly out of
scope here.

## Languages

All user-facing copy lives in two places and nothing is duplicated between
them:

* the GUI dictionaries (`zh` and `en` at the top of `client.js`) own every
  label, empty state, hint and setup form string. Both languages carry exactly
  the same key set, and the render test fails if a key is missing on either
  side. No table header or badge is hardcoded in a component.
* `locale/*.json` holds only the plugin metadata the DSH plugin manager shows
  (title, description, detail document link).

The panel copy is written for the person at the keyboard, not for the
developer: capabilities read as "Screen / Keyboard & mouse / Snapshots" instead
of `screenshot=full`, booleans render as yes/no, empty states say what to do
next, and states use everyday words (Powered off, Hibernated, Time left).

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
* Native backend extensions are ordinary shared libraries under `bin/backends/`
  next to `vmbridge.exe` (or the directory named by `VMBRIDGE_BACKEND_DIR`).
  The build stages the reference `vmbridge-backend-example.dll` there.
* Hyper-V, VMware, VirtualBox, QEMU or PVE for real VMs; the `mock` backend works
  without any hypervisor for trying the plugin out.

## Verification

```
VMBRIDGE_KERNEL=<path-to-vmbridge.exe> node --test plugin/test/host.test.mjs plugin/test/render.test.mjs plugin/test/screenshot-stream.test.mjs
```

Covers the tool table, the drift check against the kernel's MCP catalog, the
projection fold, argument translation, a real tool call through the mock backend,
command/route registrations, backend setup, session backend selection and input
validation/recording, the new GUI seats’ registration and server rendering
(live screen, controls, sidebar, header count and environment rows), pointer
mapping, and the screenshot WebSocket.
