<!-- SPDX-License-Identifier: LicenseRef-OIHS-1.2 -->
# VM bridge — plugin detail

VM bridge connects DeepSeek Harness to a local C++ kernel (`vmbridge.exe`) that
turns Hyper-V, VMware Workstation, VirtualBox, QEMU, Proxmox VE and Windows
Sandbox into one session-scoped API. The plugin itself never talks to a
hypervisor: every AI tool and browser action becomes the same kernel CLI
operation, so CLI, MCP and plugin behaviour cannot drift apart.

## What it provides

- **23 `vm_*` tools** for create/list/get/start/stop/shutdown/pause/resume/delete/
  configure, screen capture, input injection, remote connection info, preset
  query/register/remove, backend status and per-session backend choice, audit,
  grants and privilege elevation. Every call requires a short `purpose` that is
  shown in the tool card and written to the audit trail.
- **Management panel** (left sidebar, six tabs): an overview with live previews,
  sandbox countdowns and a pointer hint, the machine list, a read-only preset
  catalogue, backend cards with a setup form, shared access across sessions, and
  the activity log.
- **Live previews** over a cookie-authenticated WebSocket that pushes PNG frames;
  the single-image HTTP route remains as fallback.
- **Session-level consoles** sharing one session-scoped store: a large top
  conversation view with live screen, power/capture/delete controls and direct
  mouse or text/key input; a right-sidebar tab with status, preview and quick
  actions; a header `running/total` button; and three compact monitors in the
  chat Environment popover (machines, running machines, session backend).
  Clicking an Environment row opens the right-sidebar status tab.
- **Virtual pointer feedback** on each VM preview: after `vm_input_send` moves,
  clicks or wheels, a pointer shows the guest pixel position (mapped through the
  letterboxed preview), with Session-id ownership and a 30-second stay. This is
  a DSH CUA animations-style visual hint only; input still uses one backend or
  guest-agent pointer.
- **Backend setup wizard** in the Backend tab. It can select a backend, enter
  remote settings (PVE endpoint/token/node/storage/bridge/insecure, Hyper-V
  endpoint, QEMU/VMware/VirtualBox endpoints) and submit them through the
  authenticated Host route. Tokens are password fields, never echoed or returned
  by the route, and are stored by the kernel in its DPAPI credential store.
- **Per-session and per-operation backend selection.** A Session can choose its
  own default with `backend use <id>` / `vm_backend_use` (and clear it with
  `--clear`/`clear`). Resolution order is explicit operation override → Session
  default → global default → built-in default. The session console shows the
  source and lets the user return to the global default; VMs remember the
  backend that created them, so changing a default does not move existing VMs.
- **Sandbox janitor** and **session projection** for showing what the agent is
  doing without extra round trips.
- **Backend extension entry points** (`vm_backend_operations`,
  `vm_backend_call`): list and run extra operations supplied by a dynamically
  loaded native backend without changing this plugin.
- **Delegate elevation** through the harness shell when the host provides it;
  otherwise `uac-self` remains available.
- **Always-on system prompt**: every Agent receives the unconditional
  `vm-bridge:sandbox-first` system section, which says to prefer sandboxes and
  virtual machines for testing and debugging. It is a hard dependency with no
  configuration switch, and remains active independently of the VM tools.

## Backends

| Backend | Create / power | Screen | Input | Remote console | Presets |
|---|---|---|---|---|---|
| Hyper-V | PowerShell + Hyper-V module (local or remoting) | WMI thumbnail (where the host module is available) | WMI keyboard/mouse | `vmconnect` info | VHDX differencing (local) |
| VMware Workstation | VMX + `vmrun` | built-in loopback VNC via RFB | VNC pointer/keyboard | VNC | independent VMDK copy |
| VirtualBox | `VBoxManage` + VDI | `screenshotpng`; VNC if its extension pack is installed | keyboard; mouse/VNC only with that extension pack | only with VNC extension pack | VDI differencing |
| QEMU | `qemu-system-x86_64` + qcow2 | RFB/VNC | RFB pointer/keyboard | VNC | qcow2 backing |
| Proxmox VE | HTTPS API + API token | RFB over PVE VNC WebSocket | RFB pointer/keyboard | noVNC URL/ticket | local image upload → `import-from`; storage-native template clone |
| Windows Sandbox | `.wsb` + LogonCommand | not available | not available | not available | read-only mapped files |

Capability flags, privilege requirements and unavailable reasons are always
reported by the kernel and rendered as-is in the backend page.

## Agent and snapshots

- `vm snapshot create/list/restore/delete` is available through the kernel for
  the backends that support it. Hyper-V/VMware/VirtualBox/QEMU/PVE implement
  their native snapshot mechanisms; Windows Sandbox correctly reports that it
  cannot snapshot.
- `vmbr-agent.exe` (built from `kernel/src/agent`) is an optional Windows guest
  service for a real desktop PNG, full keyboard/mouse input, process execution
  and file upload/download. The kernel uses it automatically for screen/input
  when a VM has an agent endpoint configured. Its installer stages a logon task
  and stores the bearer token with CurrentUser DPAPI. It must run in the
  unlocked interactive user session.
- `guest info|exec|upload|download` expose the agent directly to the CLI; the
  existing `screen capture` / `input send` commands prefer a configured agent.

## Safety and boundaries

- Session isolation, cross-session grants, privilege gating and audit are
  enforced in the kernel, not in this UI.
- The management routes are cookie-authenticated and use `--as-user` only after
  the Host has checked that the caller is the authenticated browser session.
- The guest agent is plain HTTP with a bearer token that grants broad access
  inside the guest. Keep it on loopback/host-only networking and never expose it
  to an untrusted network.
- Hyper-V without the optional module, real PVE clusters, and Windows Sandbox
  features must be validated on a capable host; the kernel reports their
  availability rather than pretending to work.
- Mouse injection for VirtualBox and native WMI screen/input for Hyper-V are
  host/feature dependent and are reported per capability.

## Verification

The repository's kernel tests include unit tests for the tool/CLI contract,
real VMware/QEMU/VirtualBox smoke tests, a fake PVE API + WebSocket VNC server,
guest-agent smoke tests, and plugin Host/React rendering tests. The plugin Host
test also checks that its tool table matches the kernel MCP catalogue.

On 2026-12-17 the new session GUIs were exercised in the running DSH desktop
with temporary mock VMs: opening the top view, live preview, right-sidebar
pause/resume, following the global default, mouse/text input, the header count
and the Environment monitors. The original kernel state was restored afterwards.
