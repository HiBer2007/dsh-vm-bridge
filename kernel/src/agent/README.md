<!-- SPDX-License-Identifier: LicenseRef-OIHS-1.2 -->
# vmbr-agent (M8 guest agent)

`vmbr-agent.exe` is a standalone, native Windows HTTP/JSON service that runs **inside the guest VM**.
It gives the vmbridge kernel (and the M8 host-side backends) a small, real API for the things
Hyper-V / VMware / VirtualBox cannot do reliably through their host consoles:

- capture the interactive desktop as a PNG (`GET /screen`),
- inject keyboard and mouse input (`POST /input`),
- run a program and capture stdout/stderr/exit code (`POST /exec`),
- upload and download files (`POST /upload`, `GET /download`).

It is self-contained: Winsock2, GDI, WIC (PNG) and Win32 only, with the MSVC C/C++ runtime linked
statically on MSVC builds (no VC++ redistributable needed in the guest). It links no `vmb_core`; the
only kernel code reused is `src/util/png.cpp` (+ `src/util/error.cpp` for its failure path).
SPDX for the new files: `LicenseRef-OIHS-1.2` (the existing `png.cpp`/`error.cpp` keep their own
license).

## Build and test

```powershell
$cmake = 'C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
& $cmake -S kernel -B kernel/build-agent -G "Visual Studio 17 2022" -A x64
& $cmake --build kernel/build-agent --config RelWithDebInfo --target vmbr-agent -- /m

# CTest entry (registered in kernel/CMakeLists.txt)
& $cmake --build kernel/build-agent --config RelWithDebInfo --target vmbr-agent -- /m
ctest --test-dir kernel/build-agent -C RelWithDebInfo -R agent_smoke --output-on-failure

# or directly
powershell -NoProfile -ExecutionPolicy Bypass -File kernel/tests/agent_smoke.ps1 `
  -Exe kernel/build-agent/RelWithDebInfo/vmbr-agent.exe
```

`agent_smoke.ps1` starts the agent on an ephemeral loopback port and checks `/health`, auth
failures, both token headers, `/exec` (argv quoting with spaces/quotes/backslashes/CJK, cwd,
stderr, exit codes, timeout, spawn failure, 4 MiB truncation, child env without the token),
`/upload` + `/download` (binary, overwrite, traversal, reserved names, absolute/relative, empty
file, `Expect: 100-continue`, limits), `/input` validation (`422 UNSUPPORTED_INPUT`), concurrent
connections and `/screen`. When the test session cannot capture an interactive desktop the
screen checks accept `503 DESKTOP_UNAVAILABLE` and print the reason; otherwise a real PNG is
required AND verified. Input injection is intentionally not exercised with real events by the
smoke test (it would move/type on the developer's desktop); validation and structured errors are
tested.

## Command line and configuration

```
vmbr-agent --token <token> [--port N] [--bind ADDR] [--base-dir PATH] [--max-upload-mb N]
vmbr-agent --screen-test <png-path>
vmbr-agent --help | --version
```

| Option | Env variable | Default | Notes |
|---|---|---|---|
| `--token <token>` | `VMBRIDGE_AGENT_TOKEN` | none | **Required.** CLI wins over env. Missing/empty -> refuses to start, exit 2. |
| `--port <N>` | `VMBRIDGE_AGENT_PORT` | `48231` | `0` picks a free port; the startup line prints the actual port. |
| `--bind <addr>` | `VMBRIDGE_AGENT_BIND` | `127.0.0.1` | IPv4 literal or `localhost`; `0.0.0.0` exposes on all interfaces (warns). IPv6 is not supported. |
| `--base-dir <path>` | `VMBRIDGE_AGENT_BASE_DIR` | working directory | Root for relative `/upload` and `/download` paths. |
| `--max-upload-mb <N>` | `VMBRIDGE_AGENT_MAX_UPLOAD_MB` | `64` | 1..4096 MiB; applies only to `/upload`. |
| `--screen-test <path>` | - | - | One-shot capture to `<path>`, prints a JSON result; exit 0 ok, 3 `DESKTOP_UNAVAILABLE`, 1 other error. Does not open a port or need a token. |

Both `--name value` and `--name=value` are accepted. On success the startup line on stdout is:

```
vmbr-agent listening on 127.0.0.1:48231
```

The server handles one request per connection and always responds `Connection: close`.
`SIGINT`/Ctrl+C (console control handler) closes the listener and exits gracefully.

## HTTP conventions

- Base URL `http://127.0.0.1:48231` (or the configured bind/port). HTTP/1.0 and 1.1, `GET`/`POST` only.
- JSON is UTF-8, compact, `Content-Type: application/json; charset=utf-8`. Every response carries an
  accurate `Content-Length`. `Transfer-Encoding: chunked` is **not** supported (501
  `UNSUPPORTED_TRANSFER_ENCODING`); send `Content-Length`. `Expect: 100-continue` is supported.
- **Authentication**: every request except `GET /health` requires either
  `Authorization: Bearer <token>` or `X-Vmbr-Agent-Token: <token>`. The comparison is constant-time.
  Missing/invalid token -> `401 UNAUTHORIZED` with `WWW-Authenticate: Bearer realm="vmbr-agent"`.
  Auth is checked before routing/method checks, so unknown routes do not leak to unauthenticated
  callers. Tokens in query strings are not accepted (keeps them out of logs/URLs).
- Errors use a stable envelope:

  ```json
  {"ok": false, "error": {"code": "INVALID_ARGUMENT", "message": "human readable", "...": "details"}}
  ```

- Body limits: JSON endpoints (`/input`, `/exec`) 1 MiB; `/upload` `--max-upload-mb` (default
  64 MiB); `/exec` captures at most 4 MiB of raw stdout and 4 MiB of raw stderr (excess is drained
  and discarded, `stdout_truncated`/`stderr_truncated` are set). Request headers are capped at
  32 KiB. At most 64 concurrent connections; excess gets `503 BUSY`.

### Endpoints

#### `GET /health` (no token)

`200` -> `{ok:true, version:"0.1.0", protocol:1, user, session, pid, uptime_ms}`. Only liveness and
version/user/session metadata; no secrets. `GET /info` (token required) returns the same identity
plus `bind`, `port`, `base_dir`, virtual-screen rectangle, limits and
`capabilities: ["screen","input","exec","upload","download"]`.

#### `GET /screen` (token required)

Captures the whole virtual desktop (`SM_CXVIRTUALSCREEN`, all monitors; `origin_x/origin_y` can be
negative) with GDI `BitBlt(SRCCOPY|CAPTUREBLT)` and encodes a top-down 32bpp BGRA DIB as PNG through
WIC (`util/png.cpp`; the alpha byte is forced opaque). The process is per-monitor-DPI-aware
(`SetProcessDpiAwarenessContext(PER_MONITOR_AWARE_V2)`, falling back to `SetProcessDPIAware`), so
capture pixels and `/input` coordinates share the same physical-pixel space.

- Success: `200`, `Content-Type: image/png`, raw PNG bytes, with headers
  `X-Vmbr-Agent-Width`, `X-Vmbr-Agent-Height`, `X-Vmbr-Agent-Origin-X`, `X-Vmbr-Agent-Origin-Y`.
- Failure: JSON error envelope. `503 DESKTOP_UNAVAILABLE` with `reason` one of
  `dc_unavailable` (GetDC failed), `bitblt_failed`, `invalid_screen_metrics`,
  `black_frame` (the entire captured frame is black - typical for locked, disconnected or
  non-interactive sessions), `dib_unavailable`; a `win32_error` field is included where relevant.
  `500 PNG_ENCODE_FAILED` if WIC fails.

An entirely black frame is deliberately reported as `DESKTOP_UNAVAILABLE` rather than returning a
useless screenshot. The agent must run in the logged-on **interactive session** (not Session 0 /
a Windows service); a locked workstation or secure desktop makes capture fail or go black.

#### `POST /input` (token required)

Request body is one event object, or `{"events": [event, ...]}` (max 256). **All events are
validated before any input is injected.** Events use the same field names as the kernel
`InputEvent`:

| `kind` | Fields | Behaviour |
|---|---|---|
| `move` | `x`, `y` (ints, required) | `SetCursorPos(x, y)` in screen pixels. |
| `click` | `x`,`y` optional pair; `button`: `left` (default)/`right`/`middle`; `double`: bool (default false) | Moves first if `x`,`y` given, then `SendInput` down/up (twice for `double`). |
| `wheel` | `dx`, `dy` (ints, default 0; at least one non-zero, each +/-1000) | Wheel notches (`WHEEL_DELTA`=120 each). `dy>0` scrolls up, `dy<0` down; `dx>0` scrolls right, `dx<0` left. |
| `text` | `text` (non-empty UTF-8 string, <= 64 KiB) | `SendInput` `KEYEVENTF_UNICODE` per UTF-16 unit. `\n`/`\r`/`\r\n` become Enter, `\t` becomes Tab. NUL is rejected. |
| `key` | `key` (string) | Press+release one key. Names are case-insensitive. |
| `combo` | `combo` (string like `ctrl+shift+esc`) | Modifiers down, key down/up, modifiers up. Modifiers: `ctrl`/`control`, `alt`, `shift`, `win`/`meta`/`super`. |

Key names accepted: single ASCII letters/digits/punctuation (punctuation is resolved with
`VkKeyScanW` for the current keyboard layout; uppercase single letters are sent unshifted - use
`text` or `shift+<letter>`), `enter`/`return`, `tab`, `esc`/`escape`, `backspace`/`back`, `delete`/`del`,
`insert`/`ins`, `space`, `home`, `end`, `left`/`up`/`right`/`down` (plus `*arrow`), `pageup`/`pgup`/`prior`,
`pagedown`/`pgdn`/`next`, `pause`, `capslock`/`caps`, `numlock`, `scrolllock`/`scroll`, `printscreen`/`prtsc`/`print`/`snapshot`,
`apps`/`menu`/`contextmenu`, `ctrl`/`lctrl`/`rctrl`, `shift`/`lshift`/`rshift`, `alt`/`lalt`/`ralt`,
`win`/`meta`/`super`/`lwin`/`rwin`, `f1`..`f24`, `numpad0`..`numpad9`, `mute`, `volumeup`, `volumedown`,
`minus`, `equal`/`equals`, `comma`, `period`/`dot`, `slash`, `backslash`, `semicolon`, `apostrophe`/`quote`,
`grave`/`backtick`, `leftbracket`/`bracketleft`, `rightbracket`/`bracketright`. Combos require at least one
modifier and a final key (e.g. `ctrl+c`, `ctrl+a`, `alt+f4`, `win+r`, `ctrl+shift+esc`).

Responses:

- Single event: `{ok:true, kind, delivered:1, ...kind fields}` (e.g. `x`,`y`; `button`,`double`;
  `dx`,`dy`; `count` for text; `key`; `combo`). Batch: `{ok:true, delivered:N, results:[...]}`.
- Validation errors: `400 INVALID_ARGUMENT` (unknown `kind`, missing fields, wrong types, empty text,
  malformed combo syntax, `events` not an array, etc.).
- Unsupported input: `422 UNSUPPORTED_INPUT` with `error.kind` and `unsupported`
  (`key`, `modifier`, `secure_attention_sequence`), plus `part`/`combo`/`index` where applicable.
  Examples: unknown key name, unknown combo modifier, and `ctrl+alt+delete` (the secure attention
  sequence cannot be generated with `SendInput`). Nothing from that request is injected.
- Injection failure: `500 INPUT_FAILED` with `win32_error` (e.g. 5 `ERROR_ACCESS_DENIED` when the
  target window is elevated above the agent - UIPI - or the desktop is locked/secure/disconnected).
  `SetCursorPos` failure uses `stage:"SetCursorPos"`.

Input is injected into the agent's interactive desktop and is synchronous only to the extent that
`SendInput` has queued the events; it is not confirmation that the target application processed them.
For non-ASCII text outside the BMP, characters are sent as UTF-16 surrogate pairs via
`KEYEVENTF_UNICODE`; support for such characters ultimately depends on the target application.

#### `POST /exec` (token required)

Request: `{"command": "<exe>", "args": ["..."], "cwd": "<dir>", "timeout_ms": 30000}`.

- `command` required, non-empty, executable name or path (CreateProcessW search rules: explicit path,
  agent directory/current directory, System32/Windows, `PATH`; `.exe`/`.com` programs, not scripts).
- `args` optional array of strings. Each argument is quoted with CommandLineToArgvW-compatible rules
  (backslash/quote doubling, same algorithm as `util/process.cpp::quote_argument`), so spaces, quotes,
  backslashes and Unicode survive verbatim. **No shell is used**: `&`, `|`, `>`, `%VAR%` etc. are not
  interpreted unless you explicitly run `cmd.exe` / `powershell.exe` yourself with their flags.
  Caveat: `cmd.exe /c <command-string>` applies its own quote-stripping rules to that single string;
  avoid embedding double quotes inside a `cmd.exe /c` argument (use PowerShell, a script file, or a
  direct executable) or invoke `cmd.exe` only with a single unquoted command string.
- `cwd` optional: must be an existing directory (relative values are made absolute against the
  agent's working directory). Without it the agent's working directory is inherited.
- `timeout_ms` optional integer 1..600000, default 30000. On expiry the direct child is terminated with
  `TerminateProcess`; output readers are cancelled after a short drain so a surviving grandchild that
  inherited the pipe cannot hang the HTTP response. Grandchildren are not explicitly killed.
- Stdin is `NUL`. The child gets a `CREATE_NO_WINDOW` console-less process and inherits the agent's
  environment **without `VMBRIDGE_AGENT_TOKEN`** (a sorted Unicode block is built; `=C:` drive
  variables are preserved), so commands run through `/exec` cannot read the agent token from their
  environment even when the launcher supplied it via `VMBRIDGE_AGENT_TOKEN`.

Response on a launched process is always HTTP `200`:

```json
{"ok": true, "exit_code": 0, "stdout": "...", "stderr": "...", "timed_out": false,
 "stdout_truncated": false, "stderr_truncated": false, "duration_ms": 42}
```

`ok` is true iff the process exited before the timeout with exit code 0. Non-zero exits return
`ok:false` with the real `exit_code`; timeouts return `ok:false, timed_out:true` (the exit code after
forced termination is usually 1). stdout/stderr are captured concurrently (no pipe deadlock) and capped
at 4 MiB of raw bytes per stream. Output bytes are converted to UTF-8: UTF-8 BOM/valid UTF-8 is kept,
UTF-16 BOM output is converted, otherwise the OEM code page and then the ANSI code page are tried,
and finally invalid bytes become U+FFFD; the JSON is always valid UTF-8.

Failures to launch (e.g. executable not found) return HTTP `500` with `error.code:"EXEC_FAILED"` and
`win32_error`; request shape errors return `400 INVALID_ARGUMENT` / `INVALID_JSON`.

#### `POST /upload?path=<p>[&overwrite=0|1]` (token required)

Raw request body bytes are written to `<p>`. No multipart/form-data: `Content-Length` is required and
must be <= `--max-upload-mb`.

- `path` is URL-encoded UTF-8 (`%20`, `%5C`, ...; `+` decodes to a space). It may be:
  - **absolute** (`C:\Users\Public\a.bin`, `\\server\share\a.bin`): allowed anywhere the agent
    process can write; parent directories are created automatically;
  - **relative** (`reports/out.txt`): resolved under `--base-dir`; parent directories are created
    automatically. Relative paths containing `..` are rejected (`400 PATH_OUTSIDE_BASE`); reserved
    device names (`CON`, `NUL`, `COM1`, ...), ADS colons, `<>:"|?*`, control characters and components
    ending in a dot/space are rejected (`400 INVALID_PATH`), as are empty paths and paths naming a
    directory.
- `overwrite` defaults to `0`; `0`/`false`/`no` refuses to replace an existing file with
  `409 ALREADY_EXISTS`; `1`/`true`/`yes` replaces it atomically. Any other value -> `400 INVALID_ARGUMENT`.
- The upload is streamed to a uniquely named temporary file next to the destination and renamed with
  `MoveFileExW(MOVEFILE_WRITE_THROUGH [+ MOVEFILE_REPLACE_EXISTING])`; a failed/aborted upload never
  leaves a partial destination file. `bytes` is the number of body bytes written.
- Response: `{ok:true, path:"<resolved absolute path>", bytes:N, overwritten:bool}`.
- Errors: `400` (`INVALID_ARGUMENT` missing path, `INVALID_PATH`, `PATH_OUTSIDE_BASE`), `409 ALREADY_EXISTS`,
  `411 LENGTH_REQUIRED`, `413 PAYLOAD_TOO_LARGE` (`content_length`, `limit_bytes`), `500 UPLOAD_FAILED`
  with `win32_error`/`stage`.

#### `GET /download?path=<p>` (token required)

Path rules are the same as `/upload`. Returns `200` with `Content-Type: application/octet-stream`,
`Content-Length` of the file and the raw file bytes (streamed; not buffered in memory, not base64).
Missing file -> `404 FILE_NOT_FOUND`; directory -> `400 INVALID_PATH`; unreadable -> `403 ACCESS_DENIED`
or `500 DOWNLOAD_FAILED`.

### Error/status code reference

| HTTP | `error.code` | When |
|---|---|---|
| 400 | `BAD_REQUEST` | malformed HTTP request/headers, truncated body, conflicting lengths |
| 400 | `INVALID_JSON`, `INVALID_ARGUMENT`, `INVALID_QUERY` | JSON/schema/query validation |
| 400 | `INVALID_PATH`, `PATH_OUTSIDE_BASE` | upload/download path rules |
| 401 | `UNAUTHORIZED` | missing/wrong token |
| 403 | `ACCESS_DENIED` | download file not readable |
| 404 | `NOT_FOUND`, `FILE_NOT_FOUND` | unknown route, missing download file |
| 405 | `METHOD_NOT_ALLOWED` | wrong method for a route (with `Allow`) |
| 408 | `REQUEST_TIMEOUT` | header/body read idle timeout |
| 409 | `ALREADY_EXISTS` | upload without `overwrite=1` |
| 411 | `LENGTH_REQUIRED` | POST without `Content-Length` |
| 413 | `PAYLOAD_TOO_LARGE` | JSON > 1 MiB or upload > configured limit |
| 417 | `EXPECTATION_FAILED` | unsupported `Expect` value |
| 422 | `UNSUPPORTED_INPUT` | unknown key/combo modifier, unsupported combination |
| 431 | `HEADER_TOO_LARGE` | headers > 32 KiB |
| 500 | `INTERNAL`, `PNG_ENCODE_FAILED`, `EXEC_FAILED`, `INPUT_FAILED`, `UPLOAD_FAILED`, `DOWNLOAD_FAILED` | server-side failures, details in `win32_error`/`stage` |
| 501 | `UNSUPPORTED_TRANSFER_ENCODING` | chunked request body |
| 503 | `DESKTOP_UNAVAILABLE`, `BUSY` | no capturable desktop / connection limit |
| 505 | `HTTP_VERSION_NOT_SUPPORTED` | not HTTP/1.0 or 1.1 |

## Install inside a Windows guest

`src/agent/install.ps1` stages `vmbr-agent.exe`, `run-agent.ps1`, `install.ps1`, `README.md`,
`agent.config.json` (no secrets) and `agent.token.dpapi` into an install directory, then registers
it to start at logon in the current user's interactive session.

```powershell
# From the directory containing vmbr-agent.exe, run-agent.ps1, install.ps1, README.md:
powershell -NoProfile -ExecutionPolicy Bypass -File .\install.ps1 `
    -ExePath .\vmbr-agent.exe `
    -Token '<share-this-token-with-the-host>' `
    -Port 48231 `
    -Bind 127.0.0.1
```

- Default `-InstallDir` is `C:\ProgramData\vmbridge-agent` (needs admin unless you pass a directory
  you can write, e.g. under your profile); default `-BaseDir` is `<InstallDir>\files`.
- With no `-Token`, the script generates a random 64-hex-character token and prints it **once**;
  copy it to the host. With `-Token`, the token is not echoed.
- Token storage: DPAPI `CurrentUser` scope in `agent.token.dpapi` (entropy
  `vmbridge-agent-token-v1`). `run-agent.ps1` decrypts it for the same Windows user and passes it to
  the agent only through the `VMBRIDGE_AGENT_TOKEN` environment variable (not the command line).
  The plaintext token is not stored in `agent.config.json` or logs.
- Autostart default: scheduled task **VMBridge Agent** at logon of the current user
  (`Interactive` logon type, `Limited` run level - interactive desktop access is required for
  `/screen` and `/input`). Registering a task may require an elevated PowerShell; if registration
  fails, the script warns and falls back to a Startup-folder shortcut
  (`%APPDATA%\Microsoft\Windows\Start Menu\Programs\Startup\VMBridge Agent.lnk`) using
  `powershell.exe -WindowStyle Hidden`. `-StartupFolder` forces the Startup shortcut.
- `-StartNow` starts the registered launcher immediately; otherwise start it with
  `Start-ScheduledTask -TaskName 'VMBridge Agent'` or run `run-agent.ps1` manually.
- `-SkipRegistration` only stages files/config/token (useful for preset-image preparation or tests).
- `-Unregister` removes the scheduled task and Startup shortcut, leaving staged files in place.
- `run-agent.ps1` appends agent stdout/stderr to `<InstallDir>\logs\agent.log` and runs the agent in
  the foreground so the task tracks its lifetime. Re-running `install.ps1` overwrites the staged
  config/token/exe; the new token must then be used on the host.

### Preinstalling in a preset disk ("预设盘内预装")

The agent is plain files plus a per-user DPAPI secret, so a preset image can ship it without touching
any host backend or real image here:

1. Copy `vmbr-agent.exe`, `run-agent.ps1`, `install.ps1` and `README.md` (from
   `kernel/src/agent/`) into the preset VM image, for example `C:\vmbridge-agent\`.
2. Prefer running the installer at first logon (a first-logon `RunOnce`/SetupComplete script, or a
   provisioning step driven by the hypervisor) with the token the host has generated:
   `powershell -NoProfile -ExecutionPolicy Bypass -File C:\vmbridge-agent\install.ps1 -Token <token> -SkipRegistration` (or without `-SkipRegistration` to also create the logon task). This creates the
   DPAPI blob as the target user and the Startup/task registration in that user's context.
   Do **not** bake a DPAPI blob for another machine/user: `CurrentUser` DPAPI and user SIDs do not
   survive sysprep/generalization reliably. If the image is not generalized and the same local user
   persists, staging the blob can survive, but first-logon installation is the robust path.
3. Ensure that user is signed in interactively (auto-logon or saved session) - the agent needs the
   interactive desktop for `/screen` and `/input`; a Session 0 service or a locked screen yields
   `DESKTOP_UNAVAILABLE`/`INPUT_FAILED`.
4. Give the host the same token, the guest address/forwarded port (default `127.0.0.1:48231` inside
   the guest; the host must reach it through the hypervisor's port forwarding / guest→host
   networking or bind the agent to the host-only adapter address).
5. Optionally pre-create the logon task in the image and only stage `agent.token.dpapi` at first
   logon, or let `install.ps1` do both at first logon. Do not place the plaintext token in the image
   or in world-readable scripts if it can be avoided; generate it per VM on the host and pass it
   through the provisioning channel.

The agent never binds to a public interface unless you pass `-Bind 0.0.0.0`/another non-loopback
address. Even then it is plain HTTP with a bearer token: use a host-only/NAT network and host firewall
rules scoped to the hypervisor; never expose the port to an untrusted LAN or the internet.

## Host-side integration notes (for the kernel / M8 backends)

This change adds only the guest executable, installer, docs and tests; no existing backend, CLI,
plugin or MCP file was modified. Suggested integration shape for backends such as Hyper-V/VMware:

- **Reachability**: the host calls the agent's base URL with a short timeout for `/health` (no token)
  to report availability/version, and includes `Authorization: Bearer <token>` on everything else.
  Keep the token in the host's existing credential store (DPAPI/vault), not in preset records.
- **Capabilities**: a backend that has a reachable agent can claim screenshot + full input + exec +
  upload/download; `GET /info` reports limits and screen geometry. Treat `503 DESKTOP_UNAVAILABLE`
  and `500 INPUT_FAILED` as honest capability failures, not as retryable generic errors.
- **Screenshots**: `GET /screen` already returns PNG bytes (not base64), so the host can hand the
  body straight to the existing PNG/frame pipeline (`rfb::read_png`/WIC or store as PNG). Headers
  give width/height/origin for coordinate mapping; coordinates are virtual-desktop physical pixels.
- **Input**: send one `InputEvent` JSON object per action (or a validated batch). Map the kernel
  `InputEvent::Kind` + fields directly (`kind`, `x`, `y`, `dx`, `dy`, `button`, `double`, `text`,
  `key`, `combo`); `rfb::MouseButton` names match (`left`/`middle`/`right`). Surface
  `UNSUPPORTED_INPUT` with its `error.unsupported` detail instead of silently dropping input.
- **Exec**: POST `{command, args, cwd, timeout_ms}`; decide per backend whether "run command" is
  allowed by the capability matrix. `ok:false` with a normal HTTP 200 still carries stdout/stderr
  and exit code - do not throw on non-zero exit codes. Reserve HTTP errors (`EXEC_FAILED`, 413, ...)
  for protocol/spawn failures.
- **Files**: prefer relative `path`s so uploads land under the agent's configured base dir (which the
  host created/provisioned); use absolute paths only when the host genuinely needs arbitrary guest
  paths. URL-encode query values (`curl --data-urlencode` / `URLSearchParams` / `[uri]::EscapeDataString`).
  Delete/overwrite semantics: default upload refuses overwrite (`409`), pass `overwrite=1` to replace.
- **Security**: the token is equivalent to arbitrary code execution in the guest (by design). Treat
  it like a guest admin credential, keep the agent on loopback/host-only networking, and prefer one
  token per VM. The agent is plain HTTP; if traffic crosses an untrusted segment, terminate TLS or
  tunnel it rather than exposing the port.

## Security boundaries and known limitations

- The bearer token is the only authentication. Anyone holding it can execute arbitrary commands,
  read/write arbitrary files via absolute paths, inject input into the interactive desktop and read
  the screen. There is no per-endpoint authorization, no OS-level sandboxing of `/exec`, no TLS and
  no token rotation/revocation endpoint. Rotate by reinstalling with a new token.
- Missing/empty token -> refuses to start. Default bind is loopback; non-loopback bind prints a
  warning. `/health` is unauthenticated by design and exposes version, user, session, pid, uptime.
- Relative paths for upload/download are confined to `--base-dir` (no `..`). Absolute paths are
  intentionally allowed anywhere the agent user can access (the token already permits `/exec`).
  Junction/symlink traversal inside the base dir is not separately audited.
- Screenshot requires an unlocked interactive desktop; all-black, BitBlt failure and GetDC failure
  return `DESKTOP_UNAVAILABLE`. `/input` cannot target elevated windows from a limited agent (UIPI),
  the secure desktop, Ctrl+Alt+Delete, or the lock screen. A UAC-elevated agent is possible by
  changing the task, at the cost of a higher-privilege process.
- IPv4 only for `--bind`; one request per connection; no chunked bodies; no keep-alive/pipelining;
  no multipart uploads; `/exec` stdin is NUL; child processes are not killed as a tree on timeout
  (only the direct child is terminated; readers are cancelled so responses still complete).
- Output encoding conversion is heuristic (valid UTF-8 first, then OEM/ANSI code pages); programs
  emitting mixed or legacy encodings may see replacement characters. `cmd.exe /c` has its own
  quoting semantics (see `/exec` above).
- Primary tested environment: MSVC 19.44 / Windows x64 with Visual Studio 17 2022, Windows
  PowerShell 5.1. The smoke test was run once on the developer host, where the desktop was
  capturable; in headless/locked sessions the screen checks accept `DESKTOP_UNAVAILABLE`.
