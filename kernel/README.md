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
| M1 | grants, sandbox janitor, `privilege elevate` (uac-self) | next |
| M2 | preset disks, read-only enforcement, differencing clones | planned |
| M3 | screen capture and input injection (RFB) | planned |
| M4 | `vmbridge mcp` stdio server | planned |
| M7 | Hyper-V, VMware, VirtualBox, QEMU, PVE, Windows Sandbox backends | planned |

Backends other than `mock` currently report availability but refuse operations
with `NOT_IMPLEMENTED` / `BACKEND_UNSUPPORTED` and name their planned milestone.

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

# CLI contract smoke test (31 checks: JSON shape, exit codes, scoping, sandbox
# rules, privilege gate, UTF-8 argument handling, i18n)
powershell -NoProfile -File .\tests\smoke.ps1 -Exe .\build\vmbridge.exe

# both, through CTest
ctest --test-dir build --output-on-failure
```

## Command surface (M0)

```
vmbridge version | help | status
vmbridge setup --backend <id> [--sandbox-only] [--endpoint <url>] [--max-ttl-hours <n>]
vmbridge backend list|status|test [--backend <id>] [--available-only]
vmbridge privilege status
vmbridge vm create --name <n> [--disposition sandbox|persistent] [--expire-at <iso|+2h>]
                     [--preset ns:name] [--cpu N] [--mem MB] [--disk GB] [--iso <p>]
                     [--net nat|none] [--tag <t>]... [--backend <id>] [--start]
vmbridge vm list [--owner mine|all|<session>] [--state <s>] [--disposition <d>]
                 [--tag <t>] [--text <s>] [--preset ns:name] [--limit N] [--order ...]
vmbridge vm get|state|configure|delete <id>     # id may also be passed as --id
vmbridge vm start|stop|shutdown|pause|resume <id>
vmbridge preset list|get ...
vmbridge auth list [--owner <session>]
vmbridge audit list [--session <s>] [--vm <id>] [--limit N]
```

Global options: `--session`, `--config-dir`, `--lang`, `--purpose`, `--pretty`.

Output is always one JSON envelope: `{"ok":true,"data":...}` with exit code 0, or
`{"ok":false,"error":{"code":"...","message":"...",...}}` with exit code 1. Error
codes are stable upper-snake identifiers; `message` is human detail.

## State layout

`%LOCALAPPDATA%\vmbridge\` unless `--config-dir` or `VMBRIDGE_HOME` is set:

```
state.db          SQLite: meta, vms, presets, grants, audit, backend_profile
images\           VM disks and differencing children (M2)
images\mock\      mock backend records (one JSON file per VM)
```

## Session scoping

* `--session <id>` (or `VMBRIDGE_SESSION`) scopes everything; DSH and MCP inject it.
* A bare CLI invocation uses `local-cli:<windows-user>`, so repeated invocations
  share one scope.
* `vm list` shows only the caller's VMs; `--owner all` widens the query, but VMs of
  other sessions stay hidden (`hidden_unauthorized` in the payload) unless a grant
  exists or the caller is a human at the console.
* Touching a foreign VM without a grant fails with `NO_GRANT` and an owner hint.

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
DSH mode, or a one-time `group` grant). `vmbridge privilege elevate` itself lands
in M1; M0 delivers detection, declaration and the structured refusal.

### Test hooks

Two environment variables exist **only** for automated tests and are documented
here so they are never mistaken for production features:

| Variable | Effect |
|---|---|
| `VMBRIDGE_MOCK_PRIVILEGE=admin` | mock backend demands an elevated token for every operation |
| `VMBRIDGE_FAKE_TOKEN=none\|admin` | overrides the probed token level |

Together they exercise the full `PERMISSION_INSUFFICIENT` round-trip on an
already-elevated developer machine, which cannot otherwise reach that branch.

## Layout

```
src/util/      error codes, argv parser, text/time helpers, SQLite wrapper
src/core/      paths, i18n, privilege gate, store, session scoping, backend registry
src/backends/  mock (working), platform probes (declared, refuse operations)
src/cli/       command dispatch and the JSON envelope
tests/         doctest suites + CLI smoke script
third_party/   nlohmann/json 3.11.3, doctest 2.4.11, SQLite 3.55.0 (vendored)
```
