# vmbridge kernel

C++20 kernel and CLI behind `dsh-vm-bridge`. The CLI, the MCP server (M4) and the
DSH plugin (M5/M6) all sit on this one implementation, so behaviour, error codes
and session scoping stay identical across channels.

See the repository [PLAN.md](../PLAN.md) for the design contract and milestone
plan; this file documents how to build, run and test what exists today.

## Status

| Milestone | Scope | State |
|---|---|---|
| M0 | skeleton, CLI dispatch, JSON/error contract, SQLite store, mock backend, token probe + privilege gate, tests | **done** |
| M1 | cross-session grants, sandbox janitor (lazy + `janitor` command), `privilege elevate` uac-self round-trip, `privilege grant-group` | **done** |
| M2 | preset disks: registration metadata, read-only hardening + digest verification, differencing clones, 8 filter dimensions | **done** |
| M3 | screen capture and input injection: RFB 3.8 client, in-process test RFB server, PNG via WIC | **done** |
| M4 | `vmbridge mcp` stdio server: 21 tools, purpose enforcement, session scoping | **done** |
| M5 | DSH plugin host half (tools, projections, delegate elevation) | **done** |
| M6 | DSH plugin client half (six-tab panel, sidebar, i18n, render tests) | **done** |
| M7 | Hyper-V, VMware, VirtualBox, QEMU, PVE, Windows Sandbox backends | **done** — all seven backends implemented; VMware/QEMU/VirtualBox tested on real installations, PVE tested against a fake HTTPS API + VNC-over-WebSocket server, Hyper-V untested on a Home host without `vmms` |
| M8 | Guest agent, snapshots, native Hyper-V WMI, remote QEMU, backend wizard, live frames | **main work done** — `vmbr-agent` + host client, native snapshots, Hyper-V WMI/remote paths, VirtualBox VNC-extpack mode, QEMU over SSH, PVE tickets, plugin setup wizard and WebSocket frame stream; Hyper-V/PVE/VirtualBox-extpack still lack live-host validation |

All registered backends are real implementations. Capabilities are still
declared honestly: Hyper-V uses WMI thumbnail/keyboard/mouse (requires a
Hyper-V-capable host), VirtualBox uses keyboard-only until its optional VNC
extension pack is detected, and a configured `vmbr-agent` upgrades screen/input
to the in-guest desktop.

## Build

Requires CMake ≥ 3.24 and a C++20 compiler. MinGW-w64 GCC 16.2 and MSVC are both
verified; the vendored SQLite compiles as C.

```powershell
# MinGW + Ninja
$env:PATH = "H:\mingw64\bin;" + $env:PATH
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo `
      -DCMAKE_CXX_COMPILER=g++ -DCMAKE_C_COMPILER=gcc
cmake --build build -j 10
```

The build copies `res/i18n/*.json` next to the executable, so `--lang` works from
the build directory without installing anything.

## Test

```powershell
# unit tests (doctest)
.\build\vmbridge_tests.exe

# CLI contract smoke test (JSON shape, exit codes, scoping, sandbox
# rules, privilege gate, UTF-8 argument handling, i18n)
powershell -NoProfile -File .\tests\smoke.ps1 -Exe .\build\vmbridge.exe

# QEMU backend with fake qemu-img / qemu-system test doubles
# (FakeDir is <build>\fake-qemu\<Config> with Visual Studio generators)
powershell -NoProfile -File .\tests\qemu_fake_smoke.ps1 `
            -Exe .\build\vmbridge.exe -FakeDir .\build\fake-qemu\RelWithDebInfo

# everything, through CTest
ctest --test-dir build --output-on-failure
```

With a Visual Studio generator the executable lives under
`build-vs\RelWithDebInfo`, so run `ctest --test-dir build-vs -C RelWithDebInfo`.
CTest also runs these integration tests (each real-backend test exits 0 with
`SKIP` when its product is not installed):

| CTest name | What it exercises |
|---|---|
| `unit` | doctest suites, including VMX generation and the RFB transport/pixel-format tests |
| `cli_smoke` | CLI JSON envelope, scoping, sandbox rules, privilege gate, i18n. **Contains a real `uac-self` round-trip and may prompt UAC; skip it in non-interactive sessions.** |
| `qemu_fake_smoke` | QEMU backend against the in-repo fake `qemu-system`/`qemu-img` |
| `qemu_real_smoke` | real QEMU: create/start/RFB screenshot/input/QMP pause-resume/stop/delete, qcow2 internal snapshot create/list/restore/delete (running + paused, persists across restart), qcow2 seal + backing-file sandbox |
| `vmware_smoke` | real VMware Workstation: VMX create/configure/start/RFB capture/input/pause/stop, `vmrun` snapshot create/list/revert/delete, VMDK export + child copy |
| `virtualbox_smoke` | real VirtualBox: VBoxManage create/configure/start, `screenshotpng` + WIC decode, keyboard scancodes, pause/stop, snapshot take/list/restore/delete and running-restore CONFLICT, VDI export + differencing child |
| `pve_fake_smoke` | PVE HTTPS/API REST lifecycle, configure/resize, noVNC URL, RFB-over-WebSocket capture/input, snapshot create/list/rollback/delete, preset refusal |
| `mcp_client` | real stdio MCP client round-trip |
| `agent_smoke` | standalone `vmbr-agent`: auth, /health, /exec, /upload + /download, /screen, /input validation, concurrency |
| `agent_host_smoke` | host agent client: DPAPI token, per-VM endpoint, guest info/exec/upload/download, agent-preferred screenshot, unsupported-key refusal |
| `extension_smoke` | dynamically loaded `vmbridge-backend-example.dll`: discovery, operation manifest, `example.echo`/`example.stats`, error paths, VM lifecycle through the extension |

`qemu_real_smoke` auto-detects `VMBRIDGE_QEMU_DIR`, `C:\msys64\ucrt64\bin`,
`C:\msys64\mingw64\bin`, `C:\Program Files\qemu` and `PATH`. `pve_fake_smoke`
needs Node.js (the fake server is dependency-free) and `virtualbox_smoke` needs
the installed VirtualBox (7.2.24 was used for the recorded run).

## Command surface

```
vmbridge version | help | status
vmbridge setup --backend <id> [--sandbox-only] [--endpoint <url>] [--max-ttl-hours <n>]
               [--token <PVE API token>] [--node <node>] [--storage <storage>]
               [--bridge <bridge>] [--insecure]
               [--import-storage <PVE storage with Import content>]
               [--guest-agent <url>] [--guest-agent-token <token>]
vmbridge backend list|status|test [--backend <id>] [--available-only]
vmbridge backend use <id> [--backend <id>] | vmbridge backend use --clear
vmbridge privilege status | elevate --mode uac-self --op-ref <ref> | grant-group [--dry-run]
vmbridge vm create --name <n> [--disposition sandbox|persistent] [--expire-at <iso|+2h>]
                     [--preset ns:name] [--cpu N] [--mem MB] [--disk GB] [--iso <p>]
                     [--net nat|none] [--tag <t>]... [--backend <id>] [--start]
                     [--extra <flag|key=value>]...
                     # qemu: whpx, virtio | windows-sandbox: vgpu
                     # vmware: guest_os=..., vhv | virtualbox: ostype=...
                     # hyperv: gen2, switch=..., guest_os=...
                     # pve: node=..., storage=..., bridge=..., ostype=...,
                     #      template=<vmid>, import_from=<pve-volume>
                     # all backends: guest_agent=http://host:48231
vmbridge vm list [--owner mine|all|<session>] [--state <s>] [--disposition <d>]
                 [--tag <t>] [--text <s>] [--preset ns:name] [--limit N] [--order ...]
vmbridge vm get|state|configure|delete <id>     # id may also be passed as --id
vmbridge vm start|stop|shutdown|pause|resume <id>
vmbridge vm snapshot create <id> [--name <name>] [--description <text>]
vmbridge vm snapshot list <id>
vmbridge vm snapshot restore <id> --name <name>
vmbridge vm snapshot delete <id> --name <name>   # id may also be passed as --id
vmbridge preset list [--ns <n>] [--name <s>] [--tag <t>] [--os <o>] [--arch <a>]
                     [--backend <compat>] [--min-size <b>] [--max-size <b>]
                     [--text <s>] [--sort created_desc|name|size_asc|size_desc] [--limit N]
vmbridge preset get --id <ns:name>
vmbridge preset register --id <ns:name> --title <t> --summary <s> --detail <d>
                     (--file <image> | --from-vm <id> --yes)
                     [--os <o>] [--arch <a>] [--format <f>] [--version <v>]
                     [--tag <t>]... [--compat <backend>]...
vmbridge preset import --file <image> --id <ns:name> --title ... --summary ... --detail ...
vmbridge preset remove --id <ns:name> --yes
vmbridge screen capture <id> [--out <png>]
vmbridge screen stream <id> [--frames N] [--interval-ms N] [--out-dir <dir>]
vmbridge input send <id> [--move x,y] [--click left|middle|right [--double]]
                         [--wheel dx,dy] [--text <ascii>] [--key <name>]
                         [--combo ctrl+alt+del]
vmbridge connect info <id>
vmbridge guest info|exec|upload|download <id> [--command ...] [--arg ...] [--cwd ...]
                                              [--timeout-ms ...] [--file ...] [--to ...]
                                              [--from ...] [--out ...] [--overwrite]
vmbridge auth grant --to <session> (--vm <id> | --all) [--until <iso|+2h>] [--yes] [--note <t>]
vmbridge auth revoke [--id <id>] [--session <grantee>] [--vm <id>]
vmbridge auth list|requests
vmbridge audit list [--session <s>] [--vm <id>] [--limit N]
vmbridge janitor [--dry-run] [--daemon --interval-seconds <n>]
```

Global options: `--session`, `--config-dir`, `--lang`, `--purpose`, `--pretty`,
`--no-wipe` (skip the lazy expiry sweep for one call).

Output is always one JSON envelope: `{"ok":true,"data":...}` with exit code 0, or
`{"ok":false,"error":{"code":"...","message":"...",...}}` with exit code 1. Error
codes are stable upper-snake identifiers; `message` is human detail.

## State layout

`%LOCALAPPDATA%\vmbridge\` unless `--config-dir` or `VMBRIDGE_HOME` is set:

```
state.db          SQLite: meta, vms, presets, grants, audit, backend_profile,
                  privilege_requests
images\           VM disks and differencing children
images\vms\<id>\  per-VM child disks cloned from a preset
images\presets\   read-only preset images
images\mock\      mock backend records (one JSON file per VM)
images\qemu\      per-VM qcow2 disks, vm.json record and qemu.log
images\vmware\    per-VM VMX, VMDK and vm.json record
images\vbox\      per-VM VBox folder, VDI and vm.json record
images\hyperv\    per-VM VHDX, vm.json record, copied presets/children if any
images\pve\       per-VM vm.json record (node/vmid and last known state)
images\windows-sandbox\  per-VM sandbox.wsb, shared\start.cmd and vm.json
```

## Session scoping

* `--session <id>` (or `VMBRIDGE_SESSION`) scopes everything; DSH and MCP inject it.
* A bare CLI invocation uses `local-cli:<windows-user>`, so repeated invocations
  share one scope.
* `vm list` shows only the caller's VMs; `--owner all` widens the query, but VMs of
  other sessions stay hidden (`hidden_unauthorized` in the payload) unless a grant
  exists or the caller is a human at the console.
* Touching a foreign VM without a grant fails with `NO_GRANT` and an owner hint.

### Granting access (M1)

A grant is owned by the VM's session and is the only way another session may
reach it:

```powershell
vmbridge auth grant --to guest-session --vm 4f2a... --until +2h --yes
vmbridge auth revoke --id <grant-id>
```

* `--vm <id>` covers one VM, `--all` covers every VM the owner session creates
  (now and later).
* Without `--yes` the command asks on the console; non-interactive input is
  refused rather than silently granting.
* `--until` accepts an ISO-8601 UTC instant or a relative duration; expired grants
  stop working immediately and are purged by the janitor.

### Per-session default backend

`vmbridge backend use <id>` (or `--backend <id>`) stores a default backend for
the calling Session (`--session` / `VMBRIDGE_SESSION`); `backend use --clear`
removes it. Resolution for every backend-aware operation is: explicit operation
override (for example `vm create --backend <id>`, or the `backend` argument of
the `vm_create` tool) → Session default → global `setup` choice → built-in
default. A VM records the backend that created it, so changing a default never
moves or hides existing VMs. `status`, `backend list` and `backend status`
report the effective backend together with its source and the global/Session
values. This choice is persisted in kernel state, so CLI, MCP and DSH plugin
calls in one Session reuse it while another Session keeps its own.

## MCP server (M4)

`vmbridge mcp` speaks MCP over stdin/stdout, newline-delimited JSON-RPC 2.0. It
runs inside the kernel, so there is no Node runtime and no second implementation
of the tool semantics: each tool translates its arguments into the equivalent CLI
tokens and calls the same dispatcher the CLI uses. Scoping, auditing and the
privilege gate therefore behave identically on both channels.

| Method | Behaviour |
|---|---|
| `initialize` | Echoes a supported `protocolVersion` (2025-06-18, 2025-03-26, 2024-11-05) or the newest one, advertises `capabilities.tools` |
| `tools/list` | The 21 `vm_*` tools with JSON Schemas |
| `tools/call` | Runs the tool; failures come back as `isError: true` with a JSON payload carrying `error.code` |
| `ping` | Empty result |
| `resources/list`, `prompts/list` | Empty lists (probing clients stay happy) |
| unknown method | JSON-RPC error `-32601` |

`purpose` is mandatory for every tool: the schema requires it (1–120 characters)
and the server rejects a call that omits it, so the audit trail can never contain
an unexplained operation.

A tool failure is a *result*, not a protocol error — that is what lets a model
read `PERMISSION_INSUFFICIENT`, see the `op_ref` and retry through
`vm_privilege_elevate`. Unknown tools and unknown methods are protocol errors.

`vm_auth_request` is deliberately the one tool that does not touch the store: it
returns `status: requires_user_action` plus the exact `auth grant` command, because
a session may never widen its own visibility.

The session comes from `--session` (or `VMBRIDGE_SESSION`); two servers with
different sessions over the same store cannot see each other's VMs, which the
client test asserts end to end.

## Screen and input (M3)

The kernel speaks RFB (VNC) 3.8 itself, so the same code serves QEMU, PVE,
VirtualBox and any VMware instance with its built-in VNC enabled.

* **Capture**: `screen capture <id> [--out <png>]` returns the frame size and the
  file path; the default path is `images\screens\<vm>-<timestamp>.png`.
* **Stream**: `screen stream` writes N frames as files; the DSH plugin's
  `/vm-bridge/screenshot/stream` WebSocket pushes the same captured PNG frames
  for the monitor page (HTTP screenshot remains the fallback).
* **Input**: `input send` accepts pointer, click, wheel, text, key and combo
  actions in one call and reports the accepted event list.
* **Connect**: `connect info` describes how a human would attach (RDP/VNC/noVNC
  for real backends; the mock answers that it has no console).

Details worth knowing:

| Topic | Behaviour |
|---|---|
| Encodings | `Raw` only — universally implemented; correctness beats bandwidth |
| Pixel format | 32bpp true colour, R/G/B at shifts 16/8/0 → raw bytes are BGRA, matching the frame buffer with no swizzling |
| Auth | None only; a server demanding a password fails with a clear error |
| Coordinates | `--move 10,20` (comma form). The argv parser cannot disambiguate `--move 10 20` from a following command, so the pair is explicit |
| Text | ASCII only for now; upper case inserts Shift automatically. Unknown keys are rejected with `INVALID_ARGUMENT` |
| Combos | `ctrl+alt+del`, `ctrl+s`, `alt+f4` — modifiers are pressed in order and released in reverse |
| Wheel | RFB buttons 4/5, `dx` is the step count (negative scrolls down) |

The **test RFB server** (`rfb::TestServer`) speaks the server side in-process. The
mock backend captures through it, so `screen capture` performs a real TCP
handshake, update decode and PNG encode without any hypervisor. The same server
records pointer/key events, which is how input injection is verified.

PNG encoding uses the Windows Imaging Component (32bpp BGRA in, PNG out).

## Preset disks (M2)

A preset is a registered, read-only disk image that sandboxes are cloned from, so
a test machine is usable seconds after creation.

**Registration** requires five fields, validated together so one call reports
every gap (`PRESET_REQUIRED_FIELDS` with a `missing` array):

| Field | Rule |
|---|---|
| `id` | `namespace:name`, segments `[A-Za-z0-9._-]`, at most 64 chars |
| `title` | short display name |
| `summary` | one line for lists |
| `detail` | what the image contains, how to log in, what it is for |
| `source` | `--file <image>` to import, or `--from-vm <id> --yes` to seal a VM |

Optional: `--os`, `--arch`, `--format`, `--version`, `--tag` (repeatable),
`--compat <backend>` (repeatable).

**Read-only, three layers.** The stored copy gets a `READONLY` attribute, a deny-write
ACL entry for `S-1-1-0` (write data, append, write EA, write attributes, delete),
and — the actual guarantee — a SHA-256 digest that is re-verified before every
use. A tampered image fails with `PRESET_INTEGRITY_FAILED` even if the protection
was stripped.

> Ordering note: the attribute must be set **before** the deny ACE and cleared
> **after** it is removed, because the ACE also denies `FILE_WRITE_ATTRIBUTES`.

**Every VM from a preset gets its own child disk** (`images\vms\<id>\disk.<format>`)
and records its path in `config.disk_path`. The preset image itself is never
attached writable. Backends that cannot clone report `BACKEND_UNSUPPORTED`.

**Querying** covers eight dimensions: namespace, name substring, tag, os, arch,
backend compatibility, size range and full text over title/summary/detail/tags —
plus sort order and limit.

**Removal** needs `--yes` and is refused with `PRESET_IN_USE` (listing the
referencing VMs) while any VM still points at the preset.

The mock backend models disks as JSON descriptors, so the whole pipeline —
seal, hash, clone, verify — runs without a hypervisor; real backends implement
`export_disk` / `create_child_disk` in M7.

## Sandbox expiry (M1)

Sandboxes are disposable by contract:

* Every `vm` command first sweeps expired sandboxes (`--no-wipe` skips it once).
* `vmbridge janitor` runs the sweep explicitly; `--dry-run` reports only;
  `--daemon` streams one NDJSON envelope per sweep.
* The sweep covers all owners, because expiry cleanup is a system duty. It stops
  the VM, destroys the backend object, deletes the record and writes a
  `sandbox.expire` audit entry.
* Expired grants are purged in the same pass.

## Privilege elevation (M1)

A refusal carries a one-shot `op_ref`:

```json
{"ok":false,"error":{"code":"PERMISSION_INSUFFICIENT", ...,
  "op_ref":"62504111b8",
  "elevate_command":"vmbridge privilege elevate --mode uac-self --op-ref 62504111b8"}}
```

`vmbridge privilege elevate --mode uac-self --op-ref <ref>` replays **exactly that
command** through a UAC prompt (`ShellExecuteEx` + `runas`), waits for it, and
returns the child's result under `data.result`. Properties:

* The stored command line is replayed verbatim; the reference cannot select an
  arbitrary command.
* `--config-dir` and `--session` are injected explicitly, because an elevated
  child receives a fresh environment and must not land in another store.
* References are one-shot and expire after 24 hours.
* `--mode delegate` is replayed by the DSH plugin through its execution-privilege
  shell channel. A standalone kernel has no harness shell, so the CLI falls back
  to one `uac-self` elevation and reports `requested_mode`, `fallback` and a note.
* `vmbridge privilege grant-group` is the one-time alternative: it adds the user
  to `Hyper-V Administrators` so later operations need no prompt. `--dry-run`
  prints the exact `net localgroup` command without running it.

Internal switches used by that launcher (`--result-file`, `--privilege-elevated`)
are not part of the user-facing surface.

## Privilege gate

Every backend operation declares the token level it needs. The gate runs before
the platform is touched:

```json
{"ok":false,"error":{
  "code":"PERMISSION_INSUFFICIENT","needs":"admin","current":"none",
  "op":"vm.create","why":"Hyper-V WMI and differencing-disk operations require an elevated administrator token",
  "options":[{"id":"uac-self",...},{"id":"delegate",...}],
  "elevate_hint":"vmbridge privilege elevate --mode uac-self --op-ref <op_ref>"}}
```

The model inspects `options` and decides how to elevate (`uac-self`, `delegate` in
DSH mode, or a one-time `group` grant). `vmbridge privilege elevate` replays the
exact refused operation under a real elevated token.

### Test hooks

Environment variables used by automated tests and host overrides:

| Variable | Effect |
|---|---|
| `VMBRIDGE_MOCK_PRIVILEGE=admin` | mock backend demands an elevated token for every operation |
| `VMBRIDGE_FAKE_TOKEN=none\|admin` | overrides the probed token level |
| `VMBRIDGE_QEMU_DIR` | directory containing `qemu-system-x86_64.exe` and `qemu-img.exe`; also lets the fake-QEMU test point the backend at its test doubles |
| `VMBRIDGE_VBOX_DIR` | directory containing `VBoxManage.exe` (defaults to `Program Files\Oracle\VirtualBox` or `PATH`) |
| `VMBRIDGE_POWERSHELL` | overrides the PowerShell executable used by the Hyper-V backend (test hook / custom host) |
| `VMBRIDGE_PVE_TOKEN` | fallback PVE API token when no DPAPI-stored token is present (kept out of config files) |
| `VMBRIDGE_AGENT_TOKEN` | fallback guest-agent bearer token when `guest_agent.token` is not stored |
| `VMBRIDGE_QEMU_SSH` | override the `ssh.exe` used by QEMU remote mode (also lets tests inject a fake SSH) |
| `VMBRIDGE_SANDBOX_EXE` | test-only override for the Windows Sandbox executable path (used by the .wsb unit tests on hosts without the feature) |

The privilege hooks exercise the full `PERMISSION_INSUFFICIENT` round-trip on an
already-elevated developer machine, which cannot otherwise reach that branch.

## VM snapshots

`vm snapshot create|list|restore|delete` works on mock, QEMU, VMware Workstation,
VirtualBox, Proxmox VE and Hyper-V. Windows Sandbox keeps
`capabilities.snapshot = false`; the CLI rejects it with `BACKEND_UNSUPPORTED`
before calling the backend.

* **Names**: 2-40 characters, an ASCII letter first, then ASCII letters, digits,
  `_` or `-` (`^[A-Za-z][A-Za-z0-9_-]{1,39}$`, compatible with PVE's
  `pve-configid`). Without `--name` the CLI generates
  `snap-<UTC timestamp>-<4 hex>`. Invalid names are `INVALID_ARGUMENT`.
* **IDs**: the VM id may be positional (`vm snapshot list <id>`) or passed as
  `--id <id>`; `vm start <id>` and the other historical positional forms are
  unchanged. Every action uses `load_vm` session authorization, the `snapshot`
  privilege gate (`op = vm.snapshot`) and audit ops
  `vm.snapshot.create|list|restore|delete`, with the caller's `--purpose`.
* **JSON**: create returns the snapshot fields at the top level (`name`,
  `description`, `created_at`, `state`, plus `vm_id`, `backend`, `operation`);
  list returns `{vm_id, backend, total, snapshots:[...]}`; restore returns the
  live `state`, `restored: true`, the snapshot fields and the captured snapshot
  under `snapshot`; delete returns `{vm_id, backend, name, deleted: true}`.
  `created_at`/`state` are `null` when the backend cannot determine them. Missing
  snapshots are `NOT_FOUND`, duplicates `ALREADY_EXISTS`, and unsupported
  runtime states `CONFLICT`.
* **mock**: snapshot records live in the per-VM JSON file under `snapshots`;
  restore rolls the recorded VM state (`running`/`paused`/`off`) back and records
  survive backend/process restarts.
* **QEMU**: qcow2 internal snapshots via QMP `human-monitor-command`
  (`savevm`/`loadvm`/`delvm`/`info snapshots`). The VM must be running or paused
  (otherwise `CONFLICT`, because the QMP monitor is the control path); snapshots
  persist across stop/start. Description, creation time and captured state are
  kept in the VM's `vm.json` because qcow2 has no description field.
* **VMware Workstation**: `vmrun snapshot`, `listSnapshots`, `revertToSnapshot`
  and `deleteSnapshot`; the state after a revert is re-probed with `vmrun list`.
* **VirtualBox**: `VBoxManage snapshot <vm> take/list/restore/delete`. Taking a
  snapshot works while running; restoring while running or paused is refused
  with a clear `CONFLICT` (power the VM off first).
* **PVE**: `GET`/`POST /nodes/<node>/qemu/<vmid>/snapshot`,
  `POST .../snapshot/<snapname>/rollback` and
  `DELETE .../snapshot/<snapname>`; UPIDs are followed with `wait_task`.
* **Hyper-V**: PowerShell `Checkpoint-VM`, `Get-VMSnapshot`,
  `Restore-VMSnapshot -Confirm:$false` and `Remove-VMSnapshot -Confirm:$false`
  inside the existing `run_hyperv` local/remote wrapper.

## Guest agent (M8)

`vmbr-agent.exe` is a standalone Windows executable (built from
`src/agent/`, own CMake target) that runs inside a guest VM and exposes a small
HTTP/JSON API. It is self-contained (Winsock2 + GDI + WIC + Win32, static MSVC
runtime, no `vmb_core` link). It is intended for the interactive logged-on user
session, not Session 0.

* **Endpoints**: `GET /health` (no auth), `GET /info`, `GET /screen` (raw PNG
  plus width/height headers), `POST /input`, `POST /exec`, `POST /upload?path=...`
  and `GET /download?path=...`. Everything except `/health` requires
  `Authorization: Bearer <token>` or `X-Vmbr-Agent-Token`; the token must be
  configured (`--token` or `VMBRIDGE_AGENT_TOKEN`) or the process refuses to
  start. Bind defaults to `127.0.0.1`.
* **Security/limits**: one request per connection, HTTP (no TLS), explicit
  Content-Length (no chunked uploads), JSON 1 MiB, upload 64 MiB default, exec
  output 4 MiB/stream, timeout kills the direct child. `/exec` uses
  `CreateProcessW` with argv quoting (no shell unless you invoke one). The agent
  token is a broad guest credential; keep the agent on loopback/host-only
  networking.
* **Installer**: `src/agent/install.ps1` stages the exe, launcher, config and a
  CurrentUser-DPAPI token blob, registers a logon task (or Startup shortcut),
  or can be run with `-SkipRegistration` for preset image provisioning. See
  `src/agent/README.md` for the full API, limits and preinstall checklist.
* **Host integration**: `util/credentials` stores the shared token under
  `guest_agent.token`; `setup --guest-agent-token <token>` saves it. A VM gets an
  endpoint via `vm create ... --extra guest_agent=http://host:48231` or the
  `guest_agent.endpoint` meta fallback (`setup --guest-agent <url>`). When a VM
  has a usable endpoint+token, the kernel's `screen capture` / `screen stream` /
  `input send` automatically prefer the agent and the VM view advertises
  `screenshot/input: full` + `guest_agent: true` for that VM. Without an agent
  the original backend path is used unchanged.
* **CLI**: `guest info|exec|upload|download <id>` exposes the remaining agent
  operations. `guest exec --command <exe> --arg <value>... --cwd ... --timeout-ms ...`
  returns stdout/stderr/exit_code/timed_out; non-zero exits are data (`ok:false`)
  not protocol failures. Upload/download are binary-exact; upload defaults to
  refusing overwrite unless `--overwrite`.
* **Tests**: `agent_smoke.ps1` covers startup/auth/exec quoting/timeout/output
  cap/upload+download/validation/concurrency/screenshot; `agent_host_smoke.ps1`
  covers DPAPI setup, per-VM endpoint, capabilities, info/exec/upload/download,
  agent-preferred screen capture and a refused unsupported key. The current
  environment's interactive desktop capture produced a 5120×1600 PNG; real
  click/keyboard injection was intentionally not exercised on the host desktop.
  The scheduled-task registration branch is interchangeable with Startup
  fallback and needs a disposable guest for full validation.

## QEMU backend (M7)

Available when both `qemu-system-x86_64.exe` and `qemu-img.exe` are found (in
`VMBRIDGE_QEMU_DIR`, on `PATH`, or in `Program Files\qemu`). `backend test`
reports which half is missing and why.

* **Disks**: each VM without a preset gets `images\qemu\<ref>\disk.qcow2` from
  `qemu-img create`. A preset creates a qcow2 overlay through
  `qemu-img create -f qcow2 -F <parent fmt> -b <parent> <child>`; the read-only
  preset file is never opened for writing.
* **Process**: `vm start` spawns one detached `qemu-system-x86_64` process per VM
  with `-monitor none`, `-serial none`, a loopback VNC server
  (`-vnc 127.0.0.1:<display>`) and a loopback QMP socket
  (`-qmp tcp:127.0.0.1:<port>,server=on,wait=off`). The record stores the PID,
  ports and log path; `state` checks the PID so a crashed process becomes `off`.
  No `-display none` is added: `-vnc` is itself a QEMU display backend, and
  combining it with `-display none` suppresses framebuffer updates on real
  QEMU (the 11.1.4 test run showed this).
  `--extra whpx` requests WHPX, `--extra virtio` selects a virtio disk instead of
  the default IDE.
* **Screen / input**: `screen capture`, `screen stream`, `connect info` and
  `input send` use the same RFB client as every other VNC backend. VNC has no
  password and is bound to loopback only.
* **Power**: pause/resume use QMP `stop`/`cont`; shutdown sends ACPI
  `system_powerdown`; stop/force-stop terminates the process. QMP responses skip
  asynchronous event lines, and connect retries cover the start-up window.
* **Presets**: `preset register --from-vm` runs `qemu-img convert -O qcow2`
  (flattening the backing chain) and records format `qcow2`.
* **Remote (`--endpoint`)**: `setup --backend qemu --endpoint user@host[:port]`
  starts the remote QEMU over OpenSSH with a local `ssh -L` tunnel for VNC and
  QMP. Remote paths live under `qemu.remote_root` (default
  `$HOME/.local/share/vmbridge`), QEMU binaries can be selected with
  `qemu.remote_bin`, and remote ISO paths must already exist on that host.
  Local preset/disk upload is not supported in remote mode
  (`sandbox_disks:false`). No real SSH host was available here; a fake SSH E2E
  exercised the full remote lifecycle with real QEMU 11.1.4.

Two QEMU integration tests exist. `qemu_fake_smoke` sets `VMBRIDGE_QEMU_DIR` to
the `fake-qemu` build directory; the test doubles implement the `qemu-img`
commands above, serve a real RFB screen through the production `TestServer` on
the requested VNC port, and answer QMP. `qemu_real_smoke` runs against the
actual `qemu-system-x86_64` and `qemu-img`; the recorded run used **QEMU 11.1.4**
installed from the Tsinghua TUNA MSYS2 mirror at `C:\msys64\ucrt64\bin`. It
covered create/start/RFB screenshot/input/QMP pause-resume/stop/delete and
qcow2 preset sealing + backing-file sandbox creation.

> RFB note: the client sends the `red_max`/`green_max`/`blue_max` fields in
> network byte order. An earlier little-endian layout was tolerated by VMware's
> VNC server but made real QEMU never send a framebuffer update; it was fixed
> while testing QEMU 11.1.4 and is now exercised by the real-QEMU test.

## VMware Workstation backend (M7)

Available when `vmrun.exe` and `vmware-vdiskmanager.exe` are installed
(`Program Files (x86)\VMware\VMware Workstation` or `PATH`). Tested against
**VMware Workstation 17.6.4** on Windows 11 26200.

* **Create/configure**: generates a headless VMX (`gui.exitOnCLIHLT`, SCSI disk,
  ISO on `ide1:0`, NAT or no NIC) and creates the VMDK through
  `vmware-vdiskmanager -c -t 0`. `--extra guest_os=<id>` sets `guestOS`
  (default `other-64`); `--extra vhv` enables nested virtualization.
* **VNC**: the VMX enables the built-in VNC server on `127.0.0.1` with a free
  loopback port; screen capture and input use the shared RFB client.
* **Power**: `vmrun start nogui`, `stop soft`/`stop hard`, `pause`,
  `unpause`, `reset`; state comes from `vmrun list` and the VMX/record.
* **Presets**: `preset register --from-vm` stops the VM, copies the VMDK into the
  read-only preset store (format `vmdk`) and records the SHA-256. A sandbox from
  a preset gets an independent writable copy via `vmware-vdiskmanager -r -t 0`
  (honestly `preset_style: copied-disk`, not a linked clone).
* **Test evidence**: `vmware_smoke.ps1` runs create -> configure ->
  start -> loopback VNC connect -> 720x400 RFB PNG capture -> input ->
  pause/resume/stop -> seal preset -> sandbox from preset -> delete on the real
  installation.

## VirtualBox backend (M7)

Available when `VBoxManage.exe` is installed (`VMBRIDGE_VBOX_DIR`,
`C:\Program Files\Oracle\VirtualBox` or `PATH`). Tested against **VirtualBox
7.2.24r175303**, installed silently from the signed Oracle installer fetched
from the Tsinghua TUNA mirror.

* **Create/configure**: `createvm --basefolder ... --ostype ... --register`,
  `createmedium disk --format VDI`, `storagectl`/`storageattach`,
  `modifyvm --memory ... --cpus ... --nic1 nat|none`. `--extra ostype=<VBox ID>`
  selects the guest type (for example `Windows11_64`).
* **Power/state**: `startvm --type headless`, `controlvm pause/resume/poweroff/
  acpipowerbutton`, `showvminfo --machinereadable` for the state. Child processes
  are tracked and stopped.
* **Screen**: `controlvm <vm> screenshotpng <file>` writes a PNG; the kernel
  decodes it with WIC (`util::png::read_png`) into the same BGRA frame used by
  every other backend. This needs no extension pack.
* **Input**: `keyboardputstring` for text and `keyboardputscancode` for named
  keys/combos (US scancode set 1, including modifiers and extended keys).
  VirtualBox 7.2.24 does **not** bundle the VRDE VNC extension (the test install
  reported `No extension pack by the name 'VNC'`), and `VBoxManage controlvm`
  has no mouse injection command. Therefore without that extension the backend
  declares `input: keyboard` and `remote_connect: false`; mouse events and
  `connect info` return `BACKEND_UNSUPPORTED` with the capability explanation.
* **When a VNC extension pack is installed**: `VBoxManage list extpacks` is
  parsed for a usable VNC pack; new VMs then get VRDE VNC on loopback, full
  RFB pointer/keyboard input, `remote_connect: true` and `input: full`. The
  extension pack was not available on this host, so that branch is covered by
  parser unit tests and a fake-VBoxManage command check only.
* **Presets**: `preset register --from-vm` uses `clonemedium ... --format VDI`,
  copies the result to the preset store and runs `internalcommands sethduuid`
  on the exported file so the preset is a distinct medium. A preset-backed VM is
  created with `createmedium disk --diffparent <preset.vdi> --format VDI`
  (`preset_style: diff-medium`); the preset VDI is never attached writable.
  VM deletion uses `unregistervm --delete`; VirtualBox prunes unreferenced
  media from its registry during refresh.
* **Test evidence**: `virtualbox_smoke.ps1` runs create/configure/start ->
  `screenshotpng` capture + WIC decode -> keyboard text/key/combo -> explicit
  mouse/remote refusals -> pause/resume/stop -> seal preset -> differencing child
  start/capture -> delete/unregister.

## Proxmox VE backend (M7)

No PVE cluster is available on this workstation; the backend was exercised
against `tests/pve_fake_server.mjs`, a dependency-free Node server implementing
the PVE REST calls used below plus an RFB 3.8 server tunnelled over WebSocket.

* **Configuration**: `setup --backend pve --endpoint https://host:8006 --token
  '<user>@<realm>!<tokenid>=<secret>' [--node ...] [--storage ...] [--bridge ...]
  [--insecure]`. The endpoint/node/storage/bridge go to the `meta` table; the
  token is encrypted with Windows DPAPI (current-user scope) in
  `<config_dir>\credentials.dat`. `VMBRIDGE_PVE_TOKEN` is a fallback for
  ephemeral environments. `--insecure` accepts self-signed PVE certificates and
  is intentionally opt-in.
* **API**: WinHTTP with `Authorization: PVEAPIToken=...`. Supports
  `GET /nodes`, `GET /cluster/nextid`, `POST /nodes/<node>/qemu`,
  `GET .../status/current`, `POST .../status/{start,stop,shutdown,suspend,resume}`,
  `PUT .../config`, `POST .../resize` (grow only), `DELETE .../qemu/<vmid>`,
  task polling (`GET /nodes/<node>/tasks/<upid>/status`) and
  `POST .../vncproxy`. A VM can also be cloned from an existing PVE template
  with `--extra template=<template-vmid>`.
* **Screen/input**: `vncproxy` returns a one-shot ticket and port; the RFB 3.8
  client is attached to a `WinHTTP` WebSocket transport (binary frames,
  `Sec-WebSocket-Protocol: binary`) via the new `rfb::Transport` seam. The same
  RFB capture and input code is therefore used as for QEMU/VMware. (WinHTTP
  WebSocket APIs require Windows 8/Server 2012 or newer.)
* **Connect info**: returns `kind: novnc`, the Proxmox web-UI console URL
  (`?console=kvm&novnc=1&vmid=...&node=...`), plus the short-lived `vncproxy`
  ticket/password and a `websocket_url` for direct VNC-over-WebSocket. The API
  token is not a browser cookie, so the PVE web login is still required for the
  browser console; the ticket/password are returned only by this call and are
  not persisted or audited.
* **Presets**: local qcow2/vmdk/raw preset images are uploaded with the PVE
  multipart upload API as `content=import` to the storage configured by
  `setup --import-storage <storage>` (default `local`; that storage must have
  the Import content type enabled). The uploaded volume is then consumed with
  `scsi0=<storage>:0,import-from=<import-volume>` and the temporary import
  volume is deleted afterwards. This creates an independent imported disk, not
  a linked clone (`preset_style: import-volume`, `sandbox_disks: true`). The
  upload is streamed from the preset file (64 KiB chunks, 600 s timeout) and
  the raw upload bytes match the registered preset digest in the fake test.
  PVE storage-native linked clones from a template remain available through
  `--extra template=<vmid>`; `--extra import_from=<pve-volume>` lets PVE create
  a disk from a volume that already exists on the node (the CLI validates and
  sends `scsi0=<storage>:0,import-from=<source>`).
* **Test evidence**: `pve_fake_smoke.ps1` asserts token encryption, setup,
  backend test/capabilities, create, configure/resize, start, noVNC URL, RFB
  PNG capture over WebSocket, input, suspend/resume state mapping, shutdown,
  delete, noVNC ticket/WebSocket handling, and multipart preset upload →
  `import-from` scsi0 → temporary import-volume cleanup. A live PVE cluster was
  not available for an end-to-end validation.

## Hyper-V backend (M7)

Available on a Windows host with the Hyper-V PowerShell module and a running
`vmms`, or with a configured remote endpoint (`setup --backend hyperv --endpoint
<host>` uses PowerShell Remoting / `Invoke-Command`). On this workstation
(Windows 11 Home 26200) there is no Hyper-V module or `vmms`, so only static
review and the unavailable-diagnostic path were exercised here.

* **Create**: `New-VM`, optional `New-VHD`/`Set-VM`/`Set-VMFirmware` for
  generation 2 (`--extra gen2`), `Add-VMHardDiskDrive`, `Add-VMNetworkAdapter`.
  `--extra switch=<name>` selects a virtual switch, `--extra guest_os=<name>`
  is stored as a note.
* **Configure**: stopped-VM changes via `Set-VM`/`Set-VMHardDiskDrive`; disk
  growth only, restarting a stopped VM where required.
* **Power/state**: `Start-VM`, `Stop-VM`, `Resume-VM`, `Pause-VM`, `Save-VM`,
  `Remove-VM`; state read from `Get-VM`. Every script is wrapped in
  try/catch and returns one JSON object; stdout/stderr are drained concurrently.
* **Disks**: VHDX files live under `images\hyperv\<ref>` in local mode; presets
  are exposed as read-only VHDX and children are built with `New-VHD
  -ParentPath`. In remote mode (`hyperv.endpoint` non-empty) the VM directory is
  `C:\ProgramData\vmbridge\images\hyperv\<ref>` on the remote host (override with
  `hyperv.root`), and local preset import/export is disabled
  (`sandbox_disks:false`) because files cannot be copied through WinRM.
* **Capabilities**: `screenshot: full` via WMI v2
  `GetVirtualSystemThumbnailImage` (RGB565→BGRA in the kernel), `input: full`
  via `Msvm_Keyboard`/`Msvm_SyntheticMouse`, `remote_connect: true` returning
  `kind: vmconnect`; requires an elevated token for local operations. The WMI
  path is implemented but could only be syntax/unit tested on this Home host
  without `vmms`.

## Windows Sandbox backend (M7)

Windows Sandbox has no control API: a sandbox is a `.wsb` file launched by
`WindowsSandbox.exe`. The backend is therefore a lifecycle adapter, not a
screen/input backend.

* **Requirements**: Windows Pro/Enterprise/Education with the
  `Containers-DisposableClientVM` optional feature; Windows 11 Home does not
  include it. `backend test` reports `WindowsSandbox.exe is not present...` on
  such hosts. The backend requires an elevated token.
* **Create**: writes `images\windows-sandbox\<ref>\sandbox.wsb` plus
  `shared\start.cmd`. The `.wsb` contains `VGpu` (`--extra vgpu` enables it),
  `Networking` (`--net none` disables it), `MemoryInMB`, read-only
  `MappedFolders` for the shared folder and, when a preset is used, the preset
  store directory mapped read-only at `Desktop\presets`, and a `LogonCommand`
  that runs the start script. Preset images are exposed as files, not booted;
  `preset_style` is `mapped-dir`.
* **Power**: start launches `WindowsSandbox.exe <wsb>` and tracks the launcher
  and its child processes; stop/shutdown terminate them. Pause/resume are
  refused with `BACKEND_UNSUPPORTED`.
* **Not available**: screen capture, input injection and remote console all
  return `BACKEND_UNSUPPORTED` with the capability matrix; the host desktop is
  where the user interacts with the sandbox window.
* **Sandbox-only**: `setup --backend windows-sandbox` automatically turns on
  sandbox-only mode; creating a persistent VM on this backend fails with
  `SANDBOX_ONLY`.

On hosts without Windows Sandbox the unit tests point `VMBRIDGE_SANDBOX_EXE` at
a dummy file to exercise `.wsb` generation, configure, preset descriptors and
destroy without launching a real sandbox.

## Layout

```
src/util/      error codes, argv parser, text/time helpers, SQLite wrapper
src/core/      paths, i18n, privilege gate, store, session scoping, backend registry
src/backends/  mock, hyperv, vmware, virtualbox, pve, qemu, windows-sandbox, shared vnc/rfb helpers
src/agent/     vmbr-agent guest HTTP service + host-side agent client (client.cpp)
src/cli/       command dispatch and the JSON envelope
src/platform/  OS seam: shared-library loading (win/posix implementations)
include/       public C ABI headers (vmbridge/backend_plugin.h)
extensions/    reference dynamically loaded backend
tests/         doctest suites, CLI smoke, fake-QEMU + fake-PVE servers, real VMware/QEMU/VirtualBox smokes, agent smokes
third_party/   nlohmann/json 3.11.3, doctest 2.4.11, SQLite 3.55.0 (vendored)
```

## Backend extensions and platform layers

The kernel now has a stable native backend extension boundary: a shared library
exports `vmb_backend_entry` (see `include/vmbridge/backend_plugin.h`) and is
discovered from `<exe_dir>/backends/` (or `VMBRIDGE_BACKEND_DIR`). A loaded
extension is wrapped as a normal `Backend`; `backend list/status` reports
`origin: "extension"`, `origin: "builtin"` for the seven compiled backends and
any `extension_diagnostics`. Example:

```
vmbridge backend operations [--backend example]
vmbridge backend call example example.echo --args '{"text":"hello"}'
```

The same generic entry points are available as MCP/plugin tools
`vm_backend_operations` and `vm_backend_call`; custom operations are not
hard-coded in any of the three channels. The complete ABI, JSON operation
contract, security boundary, sample extension and platform-layer design are in
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

For build layering, the CMake targets are `vmb_core_objects` (platform-neutral
domain and extension host, no OS headers), `vmb_platform_win` (Windows
execution layer: process, WinHTTP, DPAPI, WIC, native backends, CLI/MCP server
wiring, shared-library loader) and the `vmb_core` interface target that
composes them. `src/platform/platform.hpp` is the only OS seam used by the
portable core; a POSIX loader exists and the remaining platform supply can be
replaced without touching the extension ABI. Windows is still the only
fully-linked platform implementation today.
