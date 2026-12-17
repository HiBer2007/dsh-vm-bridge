/* SPDX-License-Identifier: LicenseRef-OIHS-1.2 */
/* Copyright (C) 2026 HiBer2007 */
/*
 * vmbridge backend extension ABI, version 1.
 *
 * A backend extension is a native shared library (DLL on Windows, .so on
 * POSIX). It exports one function, `vmb_backend_entry`, returning a pointer to
 * a process-wide `vmb_backend_api` table. The table is copied by the host on
 * load; the library must keep the structure and the function pointers alive
 * until it is unloaded.
 *
 * This header deliberately uses only C types so a backend can be built with
 * any C or C++ toolchain and without linking vmbridge's internal libraries.
 * All strings are UTF-8 JSON documents (or UTF-8 operation names). Strings
 * returned by the plugin belong to the plugin and must be released with
 * `free_string`; the host copies them before releasing. Strings passed into
 * the plugin belong to the host and are only valid for the duration of the
 * call.
 *
 * Host JSON passed to `create`:
 *   {"abi_version":1,"exe_dir":"...","config_dir":"...","images_dir":"..."}
 *
 * `describe_json` returns an object:
 *   {
 *     "id": "example",                  // required, /^[a-z][a-z0-9._-]*$/
 *     "display_name": "Example",        // optional; id is shown if omitted
 *     "version": "1.0.0",               // optional
 *     "implemented": true,              // default true
 *     "available": true,                // default true
 *     "reason": "",                     // why unavailable (optional)
 *     "modes": ["local"],               // optional, default ["local"]
 *     "capabilities": {                 // optional fields default to false
 *       "create": false, "configure": false, "snapshot": false,
 *       "remote_connect": false, "sandbox_disks": false,
 *       "screenshot": "none|low|full", "input": "none|keyboard|full",
 *       "preset_style": "...", "extra": {}
 *     },
 *     "required_privilege": {"create":"none|admin", ...,
 *                            "operation":"none|admin",
 *                            "operation:example.echo":"admin"},
 *     "operations": [
 *       {"name":"example.echo","title":"Echo","description":"...",
 *        "input_schema": { JSON schema for the argument object }}
 *     ]
 *   }
 *
 * `call_json(instance, operation, request_json)` is the single dispatch entry
 * for every backend operation. It returns one JSON envelope:
 *   {"ok":true,"data": ...}
 *   {"ok":false,"error":{"code":"NOT_FOUND","message":"...","extra":{...}}}
 *
 * Reserved operations used by the host's VM lifecycle (request JSON shape):
 *   "create"   {"spec": {name,preset_id,disposition,iso,net,cpu,mem_mb,
 *                         disk_gb,extra}}       -> data {"ref":"..."}
 *   "destroy"  {"ref":"..."}                  -> data {}
 *   "power"    {"ref":"...","action":"start|stop|shutdown|pause|resume"}
 *   "state"    {"ref":"..."}                  -> data {"state":"off|running|
 *                                                paused|saved|unknown",
 *                                                "detail":{}}
 *   "configure"{"ref":"...","changes":{...}}  -> data {}
 *   "snapshot.create|restore" {ref,name,description?}
 *                                                -> data {"snapshot":{...}}
 *   "snapshot.list" {"ref":"..."}              -> data {"snapshots":[...]}
 *   "snapshot.delete" {"ref":"...","name":"..."}
 *   "preset.export" {"ref":"...","target":"..."} -> data {}
 *   "preset.child" {"parent":"...","child":"..."} -> data {"path":"..."}
 *   "screen.capture" {"ref":"..."}             -> data {width,height,
 *                                                 format:"bgra",
 *                                                 data_base64:"..."}
 *   "input.send" {"ref":"...","event":{...}}   -> data {}
 *   "connect.info" {"ref":"..."}               -> data {kind,address,...}
 * `required_privilege` may also use "operation:<name>" for one custom
 * operation; "operation" is the fallback.
 *
 * Extension-defined operations are invoked under the prefix "op:" — for
 * example operation name "example.echo" with arguments {"text":"hi"} is sent
 * as call_json(instance, "op:example.echo", "{\"args\":{\"text\":\"hi\"}}"),
 * and the host returns the envelope's `data` to the caller. Native ABI errors
 * use the same error code names as the CLI (`INVALID_ARGUMENT`, `NOT_FOUND`,
 * `BACKEND_UNSUPPORTED`, `BACKEND_ERROR`, ...).
 *
 * Concurrency: the host serializes calls to one instance under a mutex, so a
 * plugin does not need to be thread-safe for its instance. ABI version 1 is
 * the only version this host loads; a mismatched `abi_version` or a missing
 * required function pointer is rejected before the library is used.
 */
#ifndef VMBRIDGE_BACKEND_PLUGIN_H
#define VMBRIDGE_BACKEND_PLUGIN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VMB_BACKEND_ABI_VERSION 1u
#define VMB_BACKEND_ENTRY_NAME "vmb_backend_entry"

#if defined(_WIN32)
#define VMB_BACKEND_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define VMB_BACKEND_EXPORT __attribute__((visibility("default")))
#else
#define VMB_BACKEND_EXPORT
#endif

typedef struct vmb_backend_api {
  uint32_t abi_version;
  uint32_t struct_size;
  void* (*create)(const char* host_json);
  void (*destroy)(void* instance);
  char* (*describe_json)(void* instance);
  char* (*call_json)(void* instance, const char* operation, const char* request_json);
  void (*free_string)(char* text);
} vmb_backend_api;

typedef const vmb_backend_api* (*vmb_backend_entry_fn)(void);

/*
 * The extension must export this symbol. It takes no arguments and returns a
 * pointer to static storage owned by the library.
 */
VMB_BACKEND_EXPORT const vmb_backend_api* vmb_backend_entry(void);

#ifdef __cplusplus
}
#endif

#endif /* VMBRIDGE_BACKEND_PLUGIN_H */
