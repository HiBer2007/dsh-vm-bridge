# Example backend extension

`example_backend.cpp` is the reference implementation of
[`include/vmbridge/backend_plugin.h`](../../include/vmbridge/backend_plugin.h)
ABI v1. It is built as `vmbridge-backend-example.dll` and copied by CMake into
`<build>/<config>/backends/` next to `vmbridge.exe`.

It is a small file-backed backend: every VM is a JSON record under
`<config_dir>/images/example/`. It supports `create`, `configure`, `power`,
`state` and `destroy`, plus two backend-specific operations:

- `example.echo` — arguments `{"text":"..."}`, returns
  `{"message":"echo: ...","length":N}`;
- `example.stats` — returns the number of example VM records.

It deliberately does not implement snapshots, screen capture, input injection,
remote console or preset disks; its descriptor reports those capabilities as
false so the host refuses them through normal capability checks.

Try it:

```powershell
$exe = '..\..\build-vs\RelWithDebInfo\vmbridge.exe'
& $exe backend list
& $exe backend operations --backend example
& $exe backend call example example.echo --args '{\"text\":\"hello\"}'
& $exe vm create --backend example --name demo --disposition persistent
& $exe vm list
```

To write another extension, include only the public C header, export
`vmb_backend_entry` returning a static `vmb_backend_api`, and return JSON
documents with the shapes documented in the header and in
[`docs/ARCHITECTURE.md`](../../docs/ARCHITECTURE.md). You may use any JSON
library; this example uses the vendored nlohmann/json. A backend extension is
native, trusted code running in the kernel process — not a sandbox.
