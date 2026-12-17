# 架构：后端扩展 ABI 与平台分层

本文说明本轮引入的扩展边界和平台层拆分。它不改变已有 CLI 参数与返回格式；
内置后端的现有行为保持不变。

## 1. 两个正交的层

| 层 / CMake 目标 | 定位 | 内容 |
|---|---|---|
| `vmb_core_objects` | 平台无关核心（静态库） | 类型与错误、参数解析、i18n、SQLite store、会话权限的纯逻辑、后端抽象 `Backend`、后端注册表、扩展 ABI 宿主、mock 后端、CLI 工具表、MCP 工具表 |
| `vmb_platform_win` | Windows 执行层（静态库） | Win32 文本编码/进程/网络/DPAPI/WIC、真实后端实现（Hyper-V/VMware/VirtualBox/QEMU/PVE/Windows Sandbox）、CLI dispatch、MCP stdio 服务、Windows 动态库加载器 |
| `vmbridge_backend_example` | 外部后端示例（DLL） | `extensions/example/example_backend.cpp`，走公开 ABI，不依赖内部库 |
| `vmbridge` | 组合产物 | `main.cpp` + `vmb_core`（INTERFACE 目标，组合上面两层） |

`vmb_core` 现在是对外组合接口：

```cmake
add_library(vmb_core INTERFACE)
target_link_libraries(vmb_core INTERFACE
  vmb_core_objects ${VMB_PLATFORM_TARGET} vmb_sqlite)
```

因此现有目标仍然只需 `target_link_libraries(target PRIVATE vmb_core)`。Windows 专属
库（winhttp/ws2_32/…）也仅在 `if(WIN32)` 下挂到组合层。POSIX 侧的
`src/platform/posix/dynamic_library.cpp` 已提供 `dlopen` 动态库加载器，但目前还没有
完整的 POSIX 执行层（其余系统调用仍集中在 `vmb_platform_win`）；那不是 ABI 的限制，
而是下一阶段把 `vmb_platform_win` 中的进程/网络/凭据/后端实现替换成对应平台版本。

### 平台无关边界

平台无关核心不直接 `#include <windows.h>`、`<winhttp.h>` 或调用 `LoadLibrary` /
`dlopen`；加载动态库只通过 `src/platform/platform.hpp`：

```cpp
std::unique_ptr<SharedLibrary> open_shared_library(path, &error);
void* SharedLibrary::symbol(name, &error);
std::string shared_library_suffix();
```

`src/platform/win/dynamic_library.cpp` 用 `LoadLibraryExW(..., LOAD_WITH_ALTERED_SEARCH_PATH)`
实现；新增 OS 只需提供同一接口和其余平台实现。扩展作者只依赖
`include/vmbridge/backend_plugin.h`（纯 C 头文件）和任意 JSON 库，不链接
`vmb_core` 或 `vmb_platform_win`。

## 2. 后端统一接口

`src/core/backends.hpp` 中的 `Backend` 是所有后端的统一虚基类：

- VM 生命周期：`create` / `destroy` / `power` / `state` / `configure`
- 快照：`snapshot_create` / `snapshot_list` / `snapshot_restore` / `snapshot_delete`
- 预设磁盘：`supports_preset_export` / `export_disk` / `create_child_disk`
- 画面与输入：`supports_screen` / `screenshot` / `send_input` / `connect_info`
- 描述：`id` / `display_name` / `origin` / `modes` / `capabilities` / `required_privilege`
- 扩展操作：`extension_operations` + `invoke_extension`

前 7 个后端是 `Backend` 的内置实现，由 `create_backends()`（在平台层
`src/backends/probes.cpp`）创建；注册表 `BackendRegistry` 负责按 id 查找、绑定
`BackendEnv`，并叠加另一条会话级默认后端选择（`Context::backend`：显式参数 >
会话设置 > 全局 setup > 默认）。

### 动态加载

`BackendRegistry` 构造时扫描：

1. 环境变量 `VMBRIDGE_BACKEND_DIR`（用于开发/测试覆盖，单个目录）；
2. `<vmbridge.exe 所在目录>/backends/`。

每个文件名以平台共享库后缀结尾的候选都会加载；导出符号 `vmb_backend_entry`
返回 `vmb_backend_api` 表。加载器检查 `abi_version == 1`、`struct_size`、必需的函数
指针、`create()` 与 `describe_json()` 的 JSON 有效性以及 id 格式；任一失败只会写入
`backend list` 的 `extension_diagnostics` 数组，不会让内核启动失败。重复 id 被拒绝，
内置后端优先。成功加载的后端由 `DynamicBackend` 包装：

- `Backend` 的每个虚方法翻译成一次 JSON 操作调用（见第 3 节）；
- 所有调用对单个实例由互斥锁串行化（插件无需自己保证线程安全）；
- `DynamicBackend` 销毁时调用插件 `destroy`，随后卸载共享库；
- `describe()` 多返回 `origin: "extension"` 与 `operations` 清单；内置后端的
  `origin` 是 `"builtin"`。

## 3. 扩展 ABI v1

公开头文件：[include/vmbridge/backend_plugin.h](../include/vmbridge/backend_plugin.h)。

```c
typedef struct vmb_backend_api {
  uint32_t abi_version;      /* 1 */
  uint32_t struct_size;      /* sizeof(vmb_backend_api) */
  void* (*create)(const char* host_json);
  void (*destroy)(void* instance);
  char* (*describe_json)(void* instance);
  char* (*call_json)(void* instance, const char* operation, const char* request_json);
  void (*free_string)(char* text);
} vmb_backend_api;

VMB_BACKEND_EXPORT const vmb_backend_api* vmb_backend_entry(void);
```

- 返回值字符串由插件分配，宿主复制后用插件的 `free_string` 释放；
- 宿主传给插件的字符串只在本次调用内有效；
- `call_json` 统一返回 `{"ok":true,"data":...}` 或
  `{"ok":false,"error":{"code":"NOT_FOUND","message":"...","extra":{...}}}`；
  错误码名与 CLI 相同（`INVALID_ARGUMENT`、`NOT_FOUND`、`BACKEND_UNSUPPORTED`、
  `BACKEND_ERROR`、…）。

### 描述对象

`describe_json` 返回：

```json
{
  "id": "example",
  "display_name": "Example extension",
  "version": "1.0.0",
  "implemented": true,
  "available": true,
  "reason": "",
  "modes": ["local"],
  "capabilities": {
    "create": true, "configure": true, "snapshot": false,
    "remote_connect": false, "sandbox_disks": false,
    "screenshot": "none", "input": "none",
    "preset_style": "filesystem", "extra": {"note": "..."}
  },
  "required_privilege": {"create": "none", "configure": "none", "operation": "none"},
  "operations": [
    {"name": "example.echo", "title": "Echo", "description": "...",
     "input_schema": {"type": "object", "properties": {"text": {"type": "string"}},
                      "required": ["text"]}}
  ]
}
```

`capabilities` 字段与内置后端 `capabilities_to_json` 同名。`required_privilege`
既可按既有操作名（`create`/`configure`/…）指定，也可用 `operation` 作为扩展操作
默认值；`operation:<name>` 可覆盖单个操作。值为 `admin` 时走与内置后端相同的
权限门与提权路径。

### 保留操作（生命周期与设备）

宿主调用时 `operation` 使用以下保留名，参数与返回 `data`：

| operation | 请求 | 返回 data |
|---|---|---|
| `create` | `{"spec":{name,preset_id,disposition,iso,net,cpu,mem_mb,disk_gb,extra}}` | `{"ref":"..."}` |
| `destroy` | `{"ref":"..."}` | `{}` |
| `power` | `{"ref":"...","action":"start\|stop\|shutdown\|pause\|resume"}` | `{}` |
| `state` | `{"ref":"..."}` | `{"state":"off\|running\|paused\|saved\|unknown","detail":{}}` |
| `configure` | `{"ref":"...","changes":{...}}` | `{}` |
| `snapshot.create` | `{"ref","name","description"}` | `{"snapshot":{...}}` |
| `snapshot.list` | `{"ref"}` | `{"snapshots":[...]}` |
| `snapshot.restore` | `{"ref","name"}` | `{"snapshot":{...}}` |
| `snapshot.delete` | `{"ref","name"}` | `{}` |
| `preset.export` | `{"ref","target"}` | `{}` |
| `preset.child` | `{"parent","child"}` | `{"path":"..."}`（可省略，默认 child） |
| `screen.capture` | `{"ref"}` | `{"width","height","format":"bgra","data_base64":"..."}` |
| `input.send` | `{"ref","event":{...}}` | `{}` |
| `connect.info` | `{"ref"}` | 任意 `connect info` JSON 对象 |

`screen.capture` 只接受 `bgra` 与小端 4 字节/像素；返回非法尺寸/长度/编码会变成
`BACKEND_ERROR`。`preset.export`/`preset.child` 只有能力声明相应支持时才应实现；
`supports_preset_export` 由描述里的可选 `"preset_export": true` 加
`"export_format": "..."` 控制。

### 自定义操作

描述里的 `operations` 提供清单；宿主调用时 `operation = "op:" + name`，请求为
`{"args": { ... 调用方传入的参数对象 ... }}`，成功时把 `data` 原样返回。参数
模式在 `input_schema` 中给出，CLI/MCP/插件侧不会硬编码具体操作名。

## 4. CLI / MCP / 插件的统一扩展入口

不需要为每个新操作改一次 `dispatch.cpp`、`mcp/tools.cpp` 或插件工具定义：

```text
vmbridge backend operations [--backend <id>]
vmbridge backend call [--backend <id>] --operation <name> --args '<json>'
                      [--purpose <text>]
```

- `backend operations` 不带 `--backend` 时列出所有后端的扩展操作；内置后端返回空
  `operations` 数组（它们继续使用自己原有的稳定命令）。
- `backend call` 会检查操作清单、特权要求和可用性，按 `backend.call` 写入审计；
  未知操作返回 `BACKEND_UNSUPPORTED`，非法 `--args` 返回 `INVALID_ARGUMENT`。
- MCP 新增固定工具 `vm_backend_operations`、`vm_backend_call`（参数
  `{backend?, operation, args?, purpose}`）；插件注册同名工具并继续通过同一
  kernel CLI 执行。工具目录保持严格同步（MCP 与插件共 23 个工具）。
- 插件 Backend 页面继续显示现有的能力矩阵；`backend list` 的 JSON 里已带
  `origin` 与 `operations`，后续可由 GUI 直接渲染。当前查看扩展操作清单的
  用户入口是 `backend operations` 或 `vm_backend_operations` 工具。

> 这是“通用扩展入口”而不是“每个 DLL 操作自动多出一个独立 MCP 工具名”。若需要
> 自动生成专属工具，可在未来的工具注册器里读取同一份 `operations` 清单，而不必改
> 后端协议；当前保持工具目录固定，便于已有客户端和漂移测试稳定。

## 5. 示例扩展

`kernel/extensions/example/` 是完整参考实现：

- `example.echo`：`--args '{"text":"hello"}'`，返回 `{"message":"echo: hello","length":5}`；
- `example.stats`：统计它的 JSON 虚拟机记录数；
- 支持 `vm create --backend example`、`vm start`、`vm state`、`vm delete`；记录位于
  `<config_dir>/images/example/`；不实现快照/画面/输入/预设。

构建后 DLL 会被复制到 `build-vs/RelWithDebInfo/backends/`（CMake 目标
`vmbridge_backend_example`）。手动验证：

```powershell
$exe = 'kernel\build-vs\RelWithDebInfo\vmbridge.exe'
& $exe --config-dir $env:TEMP\vmbr-ext backend list
& $exe --config-dir $env:TEMP\vmbr-ext backend operations --backend example
& $exe --config-dir $env:TEMP\vmbr-ext backend call example example.echo --args '{\"text\":\"hello\"}'
```

`kernel/tests/extension_smoke.ps1`（CTest `extension_smoke`）覆盖发现、清单、
自定义调用、错误路径、ABI 版本不兼容的拒绝（`vmbridge-backend-bad-abi.dll`，
不影响已加载的正常扩展）、`vm create/start/state/delete` 与临时目录清理。
`mcp-client.mjs` 另外验证 MCP 的 `vm_backend_operations` / `vm_backend_call`。

## 6. 安全与兼容边界

- 扩展是进程内受信任的本机代码，**不是沙箱**；加载即已获得内核权限。只把经过
  审查的 DLL 放进 `backends/`；不要从不信任的目录设置 `VMBRIDGE_BACKEND_DIR`。
- 加载器使用 `LOAD_WITH_ALTERED_SEARCH_PATH`，插件私有依赖放在同一目录；不会改动
  进程全局 DLL 搜索路径。
- 宿主不在 ABI 中传递凭据或 token；`create` 只收到目录路径 JSON。需要后端凭据的
  扩展应自行管理，不能读取内核 `credentials.dat`（格式属于内部实现）。
- ABI v1 只接受 `abi_version == 1` 且结构大小不小于当前表；增加字段必须提升版本
  并提供新入口名或新表版本。
- 现有 `Backend` 的 typed 虚方法仍是内置实现的主路径，`DynamicBackend` 通过保留
  操作等价映射；对动态后端，未声明的能力由 `capabilities` 诚实报告，CLI 的能力门
  和错误码不会绕过。
- 扩展出的 `operations` 当前只由上述三个通用入口暴露；`backend list/status` 已包含
  清单，方便 GUI 或未来的自动工具注册器读取。

## 7. 相关文件

| 文件 | 作用 |
|---|---|
| `include/vmbridge/backend_plugin.h` | 公开 C ABI v1 与 JSON 协议 |
| `src/platform/platform.hpp` | 平台无关的动态库接口 |
| `src/platform/win/dynamic_library.cpp` / `src/platform/posix/dynamic_library.cpp` | 平台实现 |
| `src/core/backend_extensions.cpp` | 发现、验证、`DynamicBackend` 包装 |
| `src/core/backends.hpp/.cpp` | `Backend` 扩展虚方法、注册表、描述字段 |
| `extensions/example/` | 参考 DLL 后端 |
| `tests/extension_smoke.ps1` | 端到端扩展冒烟 |
| `src/cli/dispatch.cpp` | `backend operations` / `backend call` |
| `src/mcp/tools.cpp` / `plugin/index.js` | MCP 与插件通用工具 |
