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
| M4 | `vmbridge mcp` stdio server: 20 tools, purpose enforcement, session scoping | **done** |
| M5 | DSH plugin host half (tools, projections, delegate elevation) | **done** |
| M6 | DSH plugin client half (six-tab panel, sidebar, i18n, render tests) | **done** |
| M7 | Hyper-V, VMware, VirtualBox, QEMU, PVE, Windows Sandbox backends | **in progress** — QEMU and Windows Sandbox implemented and tested; VirtualBox / VMware / PVE / Hyper-V remain stubs |

`mock`, `qemu` and `windows-sandbox` are usable backends. The other platform
backends still report availability and refuse operations with
`NOT_IMPLEMENTED` / `BACKEND_UNSUPPORTED`, naming their planned milestone.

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

# QEMU backend end-to-end with the fake qemu-img / qemu-system test doubles
# (FakeDir is <build>\fake-qemu\<Config> with Visual Studio generators)
powershell -NoProfile -File .\tests\qemu_fake_smoke.ps1 `
           -Exe .\build\vmbridge.exe -FakeDir .\build\fake-qemu\RelWithDebInfo

# everything, through CTest
ctest --test-dir build --output-on-failure
```

With a Visual Studio generator the executable lives under
`build-vs\RelWithDebInfo`, so run `ctest --test-dir build-vs -C RelWithDebInfo`.

## Command surface

```
vmbridge version | help | status
vmbridge setup --backend <id> [--sandbox-only] [--endpoint <url>] [--max-ttl-hours <n>]
vmbridge backend list|status|test [--backend <id>] [--available-only]
vmbridge privilege status | elevate --mode uac-self --op-ref <ref> | grant-group [--dry-run]
vmbridge vm create --name <n> [--disposition sandbox|persistent] [--expire-at <iso|+2h>]
                     [--preset ns:name] [--cpu N] [--mem MB] [--disk GB] [--iso <p>]
                     [--net nat|none] [--tag <t>]... [--backend <id>] [--start]
                     [--extra <flag>]...   # qemu: whpx, virtio; windows-sandbox: vgpu
vmbridge vm list [--owner mine|all|<session>] [--state <s>] [--disposition <d>]
                 [--tag <t>] [--text <s>] [--preset ns:name] [--limit N] [--order ...]
vmbridge vm get|state|configure|delete <id>     # id may also be passed as --id
vmbridge vm start|stop|shutdown|pause|resume <id>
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

## MCP server (M4)

`vmbridge mcp` speaks MCP over stdin/stdout, newline-delimited JSON-RPC 2.0. It
runs inside the kernel, so there is no Node runtime and no second implementation
of the tool semantics: each tool translates its arguments into the equivalent CLI
tokens and calls the same dispatcher the CLI uses. Scoping, auditing and the
privilege gate therefore behave identically on both channels.

| Method | Behaviour |
|---|---|
| `initialize` | Echoes a supported `protocolVersion` (2025-06-18, 2025-03-26, 2024-11-05) or the newest one, advertises `capabilities.tools` |
| `tools/list` | The 20 `vm_*` tools with JSON Schemas |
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
* **Stream**: `screen stream` writes N frames as files. The DSH plugin streams the
  same frames over a WebSocket in M5.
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
* `--mode delegate` (route through the DSH execution-privilege channel) is
  deliberately reserved for milestone M5 and returns `NOT_IMPLEMENTED`.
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
| `VMBRIDGE_SANDBOX_EXE` | test-only override for the Windows Sandbox executable path (used by the .wsb unit tests on hosts without the feature) |

The privilege hooks exercise the full `PERMISSION_INSUFFICIENT` round-trip on an
already-elevated developer machine, which cannot otherwise reach that branch.

## QEMU backend (M7)

Available when both `qemu-system-x86_64.exe` and `qemu-img.exe` are found (in
`VMBRIDGE_QEMU_DIR`, on `PATH`, or in `Program Files\qemu`). `backend test`
reports which half is missing and why.

* **Disks**: each VM without a preset gets `images\qemu\<ref>\disk.qcow2` from
  `qemu-img create`. A preset creates a qcow2 overlay through
  `qemu-img create -f qcow2 -F <parent fmt> -b <parent> <child>`; the read-only
  preset file is never opened for writing.
* **Process**: `vm start` spawns one detached `qemu-system-x86_64` process per VM
  with `-display none`, `-monitor none`, `-serial none`, a loopback VNC server
  (`-vnc 127.0.0.1:<display>`) and a loopback QMP socket
  (`-qmp tcp:127.0.0.1:<port>,server=on,wait=off`). The record stores the PID,
  ports and log path; `state` checks the PID so a crashed process becomes `off`.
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
* **Scope**: local only for now (SSH tunnels for remote QEMU are not implemented).

The QEMU integration test sets `VMBRIDGE_QEMU_DIR` to the `fake-qemu` build
directory. The test doubles implement the `qemu-img` commands above, serve a real
RFB screen through the production `TestServer` on the requested VNC port, and
answer QMP. The test covers create/start/capture/input/pause/resume/shutdown/stop,
preset sealing, backing-file creation, and delete cleanup without QEMU installed.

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
src/backends/  mock, qemu, windows-sandbox, and platform stubs (probe, refuse)
src/cli/       command dispatch and the JSON envelope
tests/         doctest suites, CLI smoke, fake-QEMU test doubles and smoke
third_party/   nlohmann/json 3.11.3, doctest 2.4.11, SQLite 3.55.0 (vendored)
```
