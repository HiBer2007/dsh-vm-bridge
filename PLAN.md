# PLAN.md — dsh-vm-bridge：统一虚拟机管理组件

> 状态：**待用户确认**。确认之前不写任何实现代码；确认后按 §9 里程碑执行。
> 登记时间：2026-12-14（Asia/Shanghai）　工作区：`D:\DSH-PluginDEV\Sandbox`
> 需求来源：用户 2026-12-14 的 10 条要求（见 §2 映射表）＋ 同日补充的权限预检要求（§2 行 11）。

---

## 1. 目标与定位

提供一套**统一虚拟机操作 API**：把 Hyper-V、VMware Workstation Pro、Oracle VM VirtualBox、QEMU(+VNC)、Proxmox VE（PVE）以及 Windows Sandbox 的虚拟机操作——创建/配置、电源与状态操作、内部画面获取、远程连接、鼠标键盘注入——统一为同一套 API；并以 **C++ Kernel + CLI** 为核心，在其上分别搭建 **MCP 交互通道** 与 **DSH 插件交互通道**。DSH 插件除 AI 工具外还扩充 Web 界面（监视页、侧边栏、虚拟机列表与管理、后端设置，并扩充预设磁盘管理、授权管理、操作审计等页面）。

核心设计原则：

1. **Kernel 先行**：一切能力先存在于 `vmbridge` CLI（C++20）；MCP 与 DSH 插件只是 Kernel 之上的薄适配层。不装 MCP、不装 DSH 也能用 CLI 直接调用（需求 4）。
2. **会话隔离**：AI 默认只能看到并操作**本会话**创建的虚拟机；跨会话访问必须经用户明确授权（需求 1）。
3. **诚实的能力矩阵**：各后端能力差异（截图/键鼠/远程连接）显式建模，在 API 返回值与 UI 中呈现，不假装全能。
4. **AI 操作可读**：每个 AI 工具必填 `purpose`（操作简述），显示于工具调用卡片并写入审计（需求 8）。
5. **沙箱优先**：预设磁盘只读 + 差分盘，秒级创建「用后即弃」的测试机；到期自动销毁（需求 2、3）。
6. **安装期选型**：安装时选定后端（默认 Hyper-V）；可安装为仅沙箱模式（此时可用 Windows Sandbox）（需求 5、6）。
7. **权限先行**：每个操作执行前预检令牌级别；不足立即返回 `PERMISSION_INSUFFICIENT` 与可选提权方式，由 AI 抉择（Kernel UAC 自提权，或经 DSH 执行权限体系委托提权）（2026-12-14 用户补充）。

## 2. 需求映射

| # | 需求摘要 | 设计章节 | 满足方式 |
|---|---|---|---|
| 1 | 统一各虚拟化平台操作 API + 会话级实例查询（跨会话需授权） | §3 §5.3 §5.4 §7.3 | 统一对象模型与 CLI/MCP/插件三通道同构；kernel 以 `owner_session` 过滤查询，grant 表管授权 |
| 2 | 预设磁盘：只读、用于沙箱化跑工具、登记元数据（简述/详述/名称 id `命名空间:名称`）、多条件筛选 | §5.6 §7.5 | SQLite 注册表 + 只读校验 + 差分盘创建 VM；`preset list` 多筛选项；插件预设磁盘页 |
| 3 | 创建 VM 指定 沙箱（含最晚弃用时间）/常规 | §5.5 | `disposition: sandbox|persistent`；sandbox 必填 `expire_at`；janitor 到期销毁 |
| 4 | Kernel 用 C++，CLI 可直接调用；其上搭 MCP 通道与 DSH 插件通道；插件含 UI 页面（需扩充） | §5 §6 §7 | C++20 Kernel，`vmbridge` CLI；`vmbridge mcp`；DSH 插件 Host+Client 双半边 |
| 5 | 安装时选定后端，默认 Hyper-V | §5.8 | `vmbridge setup` 向导 + 插件首次打开设置页引导，默认 hyperv |
| 6 | 可仅含沙箱模式，后端可为 Windows Sandbox | §5.8 §5.7 | `--sandbox-only` 安装模式；windows-sandbox 后端（能力受限，见矩阵） |
| 7 | 支持远程主机后端：Hyper-V、QEMU+VNC、PVE | §5.10 | backend profile 区分 local/remote；WinRM/SSH/HTTPS；凭据加密存储 |
| 11 | （2026-12-14 补充）操作前先检查权限；不足立即返回，由 AI 抉择提权方式（Kernel UAC 自提权 / exec-privilege 式委托） | §5.9 §7.3 | 统一操作管线含权限预检；`PERMISSION_INSUFFICIENT` 结构化错误带可选提权方式；`vm_privilege_*` 工具族 |
| 8 | AI 操作时明确指出在干嘛（简述）并显示于工具调用 | §7.2 §7.3 §7.6 | 所有工具必填 `purpose`；自定义工具卡片高亮显示；审计落库 |
| 9 | 插件工具图标为虚拟机线条图标，出几个候选让用户选 | §8 | 4 个 36×36 线条图标候选（已画好，见 `design/icon-candidates/`） |
| 10 | i18n | §7.7 §5.11 | 插件 UI 走 Client locale（zh-CN/en-US 起步）；CLI `--lang` + 资源文件 |

## 3. 命名、仓库与许可证

- **组件名**：`dsh-vm-bridge`（符合既有约定：DSH 插件 `dsh-` 前缀）；Kernel 二进制 **`vmbridge`**；DSH 插件包名 `@local/dsh-vm-bridge`；MCP server 名 `vmbridge`。备选名见 §13。
- **项目根**：`D:\DSH-PluginDEV\Sandbox`（本 PLAN.md 所在地；C++ 构建产物体积大，不宜放 C 盘用户目录）。备选位置见 §13。
- **许可证**：LGPL-3.0（与 dsh-job-terminal、dsh-retry-now 等自建插件一致）；GitHub 仓库 `HiBer2007/dsh-vm-bridge`（gh CLI 创建，SSH）。LICENSE 文件只用官方正文（避免 GitHub 识别成 Other）。
- **目录结构**：

```
D:\DSH-PluginDEV\Sandbox\
├─ PLAN.md
├─ design/icon-candidates/        # §8 图标候选（已在库）
├─ kernel/                        # C++20 Kernel
│  ├─ CMakeLists.txt
│  ├─ src/
│  │  ├─ main.cpp                 # CLI 分发
│  │  ├─ core/                    # 状态库、会话作用域、注册表、沙箱清扫、审计
│  │  ├─ backends/                # hyperv/ vmware/ vbox/ qemu/ pve/ winsandbox/ mock/
│  │  ├─ rfb/                     # VNC(RFB) 客户端（截图/键鼠/流）
│  │  ├─ mcp/                     # MCP stdio server
│  │  └─ util/                    # JSON、子进程、WinHTTP、WIC、WMI 封装
│  ├─ third_party/                # nlohmann/json 头文件、SQLite amalgamation（vendored）
│  └─ tests/                      # doctest 单测 + mock 后端集成测试
└─ plugin/                        # DSH 插件（= bundle 包根）
   ├─ package.json                # @local/dsh-vm-bridge，dsh.bundle.patch + dsh.client
   ├─ cordis.patch.yml
   ├─ index.js                    # Host 半边：工具/投影/路由/凭据/命令
   ├─ client.js                   # Client 半边：页面/插槽/工具卡片/locale
   ├─ locale/zh-CN.json en-US.json
   ├─ bin/vmbridge.exe            # 预编译 Kernel（或 Config.kernelPath 指向外部）
   ├─ docs/DETAIL.md
   └─ icon.svg                    # 用户选定的 §8 候选
```

## 4. 总体架构

```
┌────────────────────────────────────────────────────────────────┐
│  AI / 自动化脚本 / 运维人员                                      │
└──────┬───────────────────┬─────────────────────┬────────────────┘
       │ CLI（直接调用）     │ MCP 客户端           │ DSH（Web GUI + Agent）
       ▼                   ▼                     ▼
┌──────────────┐   ┌──────────────────┐   ┌──────────────────────────────┐
│ vmbridge CLI │◄──│ vmbridge mcp     │   │ DSH 插件 @local/dsh-vm-bridge │
│  (C++ Kernel)│   │ (stdio JSON-RPC) │   │ Host：ctx.tools.register      │
│              │   │ Kernel 内实现    │   │       spawn vmbridge.exe      │
│  统一 API     │◄──┼──────────────────┼───┤ Client：main 面板页面/侧栏/     │
│  会话作用域   │   │ 工具=CLI 同构    │   │  右侧栏/工具卡片/locale        │
│  授权/审计    │   └──────────────────┘   └──────────────────────────────┘
│  预设磁盘     │              ▲                        ▲
│  沙箱清扫     │              │ spawn CLI / WS 流       │ slot/Remote/credentials
└──────┬───────┴──────────────┴────────────────────────┴
       ▼
┌────────────────────────────────────────────────────────────────┐
│ 后端抽象层（统一接口 IBackend）                                  │
│ hyperv(local/remote) │ vmware │ vbox │ qemu+VNC(local/remote)   │
│ pve(remote) │ windows-sandbox │ mock（开发/CI）                   │
└────────────────────────────────────────────────────────────────┘
```

- 三通道**同构**：MCP 工具、DSH 插件工具与 CLI 子命令一一对应、参数同名（含 `purpose`）。Kernel 是唯一业务实现处。
- DSH 插件 Host 半边通过 `ctx.get('subprocess')` 或 `child_process` 生成 `vmbridge.exe` 进程并解析 JSON；屏幕流经 `webServer.registerUpgrade` 的 WebSocket 路由代理 Kernel 帧流。
- 远程后端凭据：DSH 模式优先存 `ctx.credentials.modifyRecord()`；CLI 模式存 DPAPI 加密的本地凭据库。

## 5. Kernel 设计（C++）

### 5.1 技术选型

| 项 | 选择 | 理由 |
|---|---|---|
| 标准 | C++20 | 协程/结构化绑定可用，本机 GCC 16.2 与 MSVC 均支持 |
| 构建 | CMake ≥3.24 + CTest | 跨 MSVC/MinGW；M0 探测本机优先 MSVC，否则 `H:\mingw64` GCC 16.2 |
| JSON | nlohmann/json（vendored 头文件） | 单头、稳 |
| 状态库 | SQLite amalgamation（vendored） | 预设磁盘多条件筛选、审计查询天然 SQL；单文件、无服务进程 |
| HTTP(S) | WinHTTP（PVE REST、远程 API） | 原生无第三方依赖 |
| 截图编解码 | WIC（Windows Imaging Component） | 原生 PNG 编解码 |
| 子进程 | Win32 CreateProcess 封装 | 调 powershell.exe / ssh.exe / VBoxManage / vmrun / qemu-img |
| Hyper-V | WMI `root\virtualization\v2`（COM）+ PowerShell 兜底 | 原生快；复杂操作（差分盘、Export）走 PS 一行命令 |
| VNC | 自实现 RFB 3.x 客户端（~1.5k 行） | 截图/键鼠/帧流三用途；无重依赖 |
| 单测 | doctest | 轻量、快 |
| i18n | JSON 资源文件（`res/i18n/<lang>.json`） | 与插件 locale 风格一致 |

不引入 libvirt：目标平台以 Windows 宿主为主，libvirt 在 Windows 上对 Hyper-V/VMware/VBox 覆盖不全且引入重量级服务。

### 5.2 数据模型（SQLite，`%LOCALAPPDATA%\vmbridge\state.db`）

```
vms        (id TEXT PK, backend, backend_ref, name, owner_session,
            disposition /*sandbox|persistent*/, expire_at, state, config JSON,
            preset_id?, tags, created_at, updated_at, last_purpose)
presets    (id TEXT PK /*ns:name*/, namespace, name, title, summary /*简单描述*/,
            detail /*详细描述*/, os, arch, tags, format, size_bytes, file_path,
            sha256, backend_compat, version, created_at, read_only=1)
grants     (id PK, owner_session, grantee_session, vm_id? /*null=全部*/,
            until, granted_by, note, created_at)
audit      (id PK, ts, session, vm_id?, op, purpose, args JSON, result, privilege JSON)
backend_profile (id PK, type /*hyperv|...*/, mode /*local|remote*/, endpoint,
            credential_ref, extra JSON, is_active)
meta       (key, value)   /* 安装期后端选择、sandbox_only、schema 版本 */
```

- 预设磁盘镜像与差分盘放 `%LOCALAPPDATA%\vmbridge\images\`（可用 Config 改目录）。
- 预设镜像文件设 **只读 ACL + kernel 每次 hash 校验**，注册后不可被 VM 写入（VM 一律挂差分盘/写时复制副本）。

### 5.3 CLI 命令面（统一 API，全部 JSON 输出）

全局参数：`--session <id>`（作用域，DSH/MCP 自动注入）、`--config-dir`、`--lang`、`--json`（默认开）。

```
安装/后端
  vmbridge setup [--backend <id>] [--sandbox-only] [--remote <profile>]   # 交互向导，写 meta；默认 hyperv
  vmbridge backend list                 # 支持的后端 + 本机可用性探测
  vmbridge backend status               # 当前后端、能力矩阵、版本
  vmbridge backend test                 # 连接/能力自检

实例（需求 1、3：会话作用域 + 沙箱）
  vmbridge vm create --name N [--preset ns:name] [--disposition sandbox|persistent]
                      [--expire-at ISO8601|+2h]   # sandbox 必填
                      [--cpu N] [--mem GB] [--disk GB] [--iso path] [--net nat|none] ...
  vmbridge vm list [--state ...] [--disposition ...] [--tag ...] [--text 关键词]
                   [--owner mine|all|<sessionId>] [--json]      # 默认 mine；all 需要授权或用户上下文
  vmbridge vm get <id>                  # 含后端能力子集、沙箱剩余时间
  vmbridge vm configure <id> [--cpu ...]
  vmbridge vm start|pause|resume|stop [--force] <id>
  vmbridge vm shutdown <id>             # 优雅关机（后端信号）
  vmbridge vm delete <id> [--purge]     # 删实例+差分盘
  vmbridge vm snapshot <id> --name ...  # 仅 persistent
  vmbridge vm state <id> / vm metadata <id> --set k=v ...

画面 / 键鼠 / 远程连接（需求 1）
  vmbridge screen capture <id> --out <png> [--max-w ...]      # 按 §5.7 路线
  vmbridge screen stream <id> [--ws-port ...|--stdout]        # 帧流
  vmbridge input send <id> --move x y | --click left|right|double | --wheel dx dy
                        | --text <str> | --key <key> | --combo ctrl+s
  vmbridge connect info <id>            # RDP/VNC/noVNC 地址 + 一次性凭据/票据

预设磁盘（需求 2）
  vmbridge preset register --from-vm <id> [--disk <idx>] --id ns:name --title T
                           --summary S --detail D [--os ...] [--arch ...] [--tag ...]
                           [--user-confirm]                   # 封盘需确认；AI 工具路径带用户确认
  vmbridge preset import --file <img> ...（同上元数据）
  vmbridge preset list [--ns] [--name~] [--tag] [--os] [--arch] [--backend 兼容]
                       [--size min..max] [--text 关键词(全文)] [--sort created|name|size]
  vmbridge preset get <id> / preset remove <id> [--confirm]

授权（需求 1：跨会话）
  vmbridge auth grant --to <session> [--vm <id>|--all] [--until ISO]   # 控制台交互确认
  vmbridge auth revoke [--id ...|--session ...]
  vmbridge auth list / auth requests     # 待确认请求（DSH 卡片确认路径）

权限（2026-12-14 补充）
  vmbridge privilege status             # 当前令牌级别、各后端操作所需权限、可用提权方式
  vmbridge privilege elevate --mode uac-self|delegate --op-ref <ref>   # AI 抉择后显式提权重试
审计
  vmbridge audit list [--session] [--vm] [--limit N]

通道与维护
  vmbridge mcp [--session <id>]           # MCP stdio server（§6）
  vmbridge janitor [--daemon]             # 沙箱到期清扫（被动触发亦可）
  vmbridge version / status
```

**统一操作管线**：参数解析 → 会话作用域/授权检查 → **权限预检（§5.9）** → 后端执行 → 审计（含提权路径）。

**输出约定**：成功 `{"ok":true,"data":...}` 退出码 0；失败 `{"ok":false,"error":{"code","message","hint?","backend?"}}`，错误码枚举（`NOT_FOUND`、`NO_GRANT`、`PERMISSION_INSUFFICIENT`、`BACKEND_UNSUPPORTED`、`PRESET_REQUIRED_FIELDS`、`SANDBOX_EXPIRED`…）。所有命令帮助文本走 i18n 资源。

### 5.4 会话作用域与跨会话授权（需求 1）

- **默认隐藏**：`vm list/get` 一律按 `owner_session = --session` 过滤；后端里的"野生"虚拟机（非本组件创建）**不出现在 AI 视野**，只能经 `--owner all` + grant 或 UI（用户自己看）。
- **授权模型**：`grants` 表记录「谁(owner_session) 授权 谁(grantee_session) 访问哪个 VM（或全部）直到何时」。grant 只能由 **属主会话的用户** 发起：
  - CLI：`auth grant` 控制台 `y/n` 交互确认（`--yes` 显式跳过交互仅限人类脚本场景）。
  - DSH 插件：AI 调 `vm_auth_request` 工具 → Host 落一条 `pending` 请求 → **用户在界面确认卡片/授权页点「允许」**后才生效（一次性 / 限时两种粒度）。用户可在授权页随时撤销。
  - MCP：请求卡片不可用时，MCP 工具返回明确的「需用户在宿主机执行 `vmbridge auth grant ...`」指引。
- Kernel 层强制：所有 vm 操作入口统一过 `requireAccess(session, vm)`；未命中 owner/grant 即返回 `NO_GRANT`。
- 审计表记录每次操作（含 purpose），用户可在插件审计页看到「哪个会话、何时、对哪台 VM、干了什么」。

### 5.5 沙箱生命周期（需求 3）

- `vm create` 必填 `disposition`；`sandbox` 必填 `expire_at`（ISO8601 或 `+2h` 相对；上限可在 Config 配置，默认 24h）。
- 到期动作：优雅关机 → 等待 → 强制停止 → 删除实例与差分盘 → 审计记录 `SANDBOX_EXPIRED`。
- 清扫器：两种实现并存——(a) 惰性：每次 CLI 调用先扫过期项；(b) 常驻：`vmbridge janitor --daemon`（DSH 插件 Host 侧以 ctx.timer 周期触发亦可）。
- UI 沙箱卡片显示剩余时间（定宽数字槽位 + `---` 占位，遵循既有 UI 纠正条目）。

### 5.6 预设磁盘（需求 2）

- **登记字段**：`id`=`命名空间:名称`（如 `tools:win11-base`）、`title`、`summary`（简单描述，一句话）、`detail`（详细描述，Markdown 文本：含什么工具、登录方式、注意事项）、`os`、`arch`、`tags[]`、`backend_compat[]`、`version`。AI 登记时 summary/detail/id 三者必填（Kernel 校验非空非模板）。
- **来源**：① 从本会话沙箱 VM 封盘（`preset register --from-vm`：关机 → 转格式 → 只读化 → 入库）；② 导入现成镜像文件。
- **只读保证**：入库文件设只读 ACL；每次使用前 hash 校验；VM 创建一律基于它做**差分盘**（Hyper-V: VHDX parent；QEMU: qcow2 backing；VBox: 差异介质；VMware: linked clone；PVE: linked clone）。预设盘本身永不挂为可写。
- **查询**：`preset list` 提供命名空间、名称模糊、tag、os/arch、后端兼容、大小区间、创建时间排序、`--text` 全文（标题+简述+详述+tags）共 8 个筛选项；工具侧 `vm_preset_query` 同参数。
- **删除保护**：有活跃差分盘引用时拒绝删除（列出引用）。

### 5.7 后端抽象与能力矩阵

`IBackend` 接口（创建/配置/电源/状态/截图/键鼠/连接信息/差分盘工厂），各后端实现，并**显式声明能力**（`capabilities{create, configure, screenshot: none|low|full, input: none|full, remoteConnect, snapshot, presetStyle}`）。API 返回与 UI 渲染都基于该声明做能力适配，而不是碰运气。

| 后端 | 模式 | 所需权限 | 截图 | 键鼠 | 远程连接 | 预设盘 |
|---|---|---|---|---|---|---|
| Hyper-V | 本地+远程（真机未实测） | admin（本地） | WMI 缩略图 RGB565 ✓ | WMI Msvm_Keyboard/SyntheticMouse ✓ | vmconnect | VHDX 差分盘（远程模式禁用本地预设） |
| VMware Workstation | 本地 | none | 内嵌 VNC → RFB ✓ | 内嵌 VNC → RFB ✓ | VNC（回环） | 独立 VMDK 拷贝（copied-disk） |
| VirtualBox | 本地 | none | controlvm screenshotpng ✓；检测到 VNC 扩展时 RFB ✓ | 默认键盘（keyboardputstring/scancode）；VNC 扩展包存在时鼠标+键盘 full | 默认无；VNC 扩展包存在时回环 VNC | VDI 差异介质 ✓ |
| QEMU+VNC | 本地+远程（SSH，fake 验证） | none | RFB ✓ | RFB ✓ | VNC（本地或经 SSH 隧道） | 本地 qcow2 backing；远程模式禁用本地预设 |
| PVE | 远程 | none（API Token） | VNC WebSocket → RFB ✓ | VNC WebSocket → RFB ✓ | noVNC URL + vncproxy ticket/password + websocket_url（PVE 网页登录仍需） | 本地预设 multipart 上传 `content=import` → `import-from`（`--import-storage`，独立导入盘）；`--extra template=<vmid>` linked clone；`--extra import_from=<volume>` |
| Windows Sandbox | 本地 | admin（M7 实测标注） | ✗ | ✗ | ✗ | 只读映射目录+启动脚本（模拟） |
| mock | 本地(开发) | none | 测试 RFB 源 ✓ | ✓ | — | 假盘 |

**画面/键鼠三路线**（按后端择优，全部封装进统一 API）：
1. **RFB/VNC**（QEMU、PVE、VBox、开 VNC 的 VMware）：自实现 RFB 客户端——capture（单帧 PNG）、stream（帧流 WS）、input（指针事件 + scancode）。
2. **原生接口**（VBox scancode、vmrun captureScreen、Hyper-V WMI 缩略图）。
3. **guest-agent 增强（后续里程碑）**：预设磁盘内预装 `vmbr-agent`（Guest 内 HTTP 服务：截屏/键鼠/exec/文件上传），补齐 Hyper-V/VMware 的「高清截图+键鼠」。预设盘天然带 agent，正好服务「沙箱化跑工具」主场景。

`connect info` 统一返回：`{kind: rdp|vnc|novnc, address, one_time_credential|url, expires_at}`，DSH 界面提供「打开远程连接」按钮（novnc 直接内嵌监视页，rdp/vnc 交系统客户端）。

### 5.8 安装期后端选择与 sandbox-only（需求 5、6）

- `vmbridge setup`：交互向导（列表+探测结果+能力说明）→ 选后端（**默认 Hyper-V**）→ 远程则录入主机/凭据 → 写 `meta`。之后 CLI/插件全部按 `meta.active_backend` 走。
- `--sandbox-only`：安装为**仅沙箱模式**——`vm create` 强制 `disposition=sandbox`，persistent 被拒（错误码 `SANDBOX_ONLY`）；后端可选 `windows-sandbox`（无需 Hyper-V）。此模式解除需重跑 setup。
- DSH 插件：安装后首次打开「后端设置」页触发同样的引导（默认 Hyper-V）；后端可后期在设置页更换（= 重跑 setup 向导），页面显示能力矩阵变化提醒。
- Windows Sandbox 后端：生成 `.wsb`（vGPU/网络开关、只读映射预设工具目录、LogonCommand 启动脚本）；能力声明 `screenshot:none, input:none`——AI 调 screen/input 时返回明确的 `BACKEND_UNSUPPORTED`+说明。UI 能力矩阵如实展示。

### 5.9 权限预检与提权（2026-12-14 用户补充要求）

**原则：先检查、再执行；不足立即返回「权限不足」，把提权方式的选择权交给 AI。**

- **权限声明**：每个后端操作声明 `requiredPrivilege ∈ {none, admin}`（Hyper-V 的 WMI/差分盘、Windows Sandbox 启动、系统路径写入等声明为 admin；mock、PVE 远程 API 等为 none）。§5.7 能力矩阵增加「所需权限」列，`backend status` 与设置页同步展示。
- **预检**：Kernel 以进程令牌（TokenElevationType、组成员检查）判定当前级别；`requiredPrivilege > 当前级别` 时不执行，立即返回结构化错误：

```json
{"ok": false, "error": {
  "code": "PERMISSION_INSUFFICIENT", "needs": "admin", "op": "vm.start",
  "why": "Hyper-V WMI 操作需要管理员令牌",
  "options": [
    {"id": "uac-self", "desc": "Kernel 经 UAC 弹窗自提权后重试本操作"},
    {"id": "delegate", "desc": "DSH 模式下经执行权限体系（exec-privilege 机制）路由提权"},
    {"id": "group",    "desc": "安装向导一次性把当前用户加入 Hyper-V Administrators 组"}
  ]}}
```

- **AI 抉择路径**：
  1. `vm_privilege_status`：查当前令牌级别、各后端所需权限、可用提权方式；
  2. `vm_privilege_elevate {mode, op_ref}` 显式选择提权方式后重试原操作：
     - `uac-self`：Kernel 以 `runas` 自提权执行该操作（UAC 弹窗由用户确认；单次生效，不留驻提权进程）。CLI 与 MCP 模式可用；
     - `delegate`（仅 DSH 插件模式）：经 DSH 执行权限体系提权——M5 实现期先实测 dsh-exec-privilege 的 worker/subprocess 桥接面，把 kernel 子进程路由到提权 worker（用户在 DSH 执行权限确认框放行）；不可桥接时回退 `uac-self` 并在结果中说明；
  3. 或改走无需权限的替代路径（换后端/远程后端），工具描述中写明。
- **安装向导**（§5.8）新增权限页：探测当前令牌 → Hyper-V 场景推荐一次性加入 `Hyper-V Administrators` 组（此后免 UAC）→ 或选「每次操作 UAC」/「DSH delegate」；选择写入 meta，`backend status` 与设置页可见。
- **审计**：`audit.privilege` 字段记录（所需级别、是否提权、方式），审计页展示。
- Windows Sandbox 的实际所需权限在 M7 实测后写入 §5.7 矩阵。

### 5.10 远程后端与凭据（需求 7）

- `backend_profile(mode=remote)`：Hyper-V → PowerShell Remoting/WinRM；QEMU → `ssh.exe` 隧道 QMP/VNC；PVE → WinHTTP REST（API Token）。
- 凭据：CLI 模式 → DPAPI 加密落 `%LOCALAPPDATA%\vmbridge\credentials.dat`；DSH 模式 → `ctx.credentials.modifyRecord()` 存取，Host 调 kernel 时经环境变量一次性注入，不落会话日志。
- 远程连接失败重试与超时统一在 backend 层；`backend test` 出诊断报告。

### 5.11 输出与 i18n（需求 10，Kernel 侧）

- `--lang` / `meta.lang` / `LANG` 环境变量；资源文件 `res/i18n/en.json`、`zh-CN.json`，缺键回退 en。错误码 + 本地化消息双层：程序化消费用 code，人读用 message。

## 6. MCP 通道

- **实现**：`vmbridge mcp` **在 Kernel 内实现**（stdio JSON-RPC 2.0，MCP 协议 2025-06-18 与 2024-11-05 双兼容；capabilities: tools）。零 Node 依赖，单二进制。备选方案（Node 薄包装壳）记于 §13，未获同意不采用。
- **会话作用域**：MCP server 启动参数/环境 `--session`；多个 MCP 客户端各起各的 server 进程、各带各的 session id，天然隔离。
- **工具清单**与 CLI 同构（`vm_create` `vm_list` `vm_get` `vm_start` `vm_stop` `vm_shutdown` `vm_delete` `vm_configure` `vm_screen_capture` `vm_input_send` `vm_connect_info` `vm_preset_query` `vm_preset_get` `vm_preset_register` `vm_auth_request` `vm_backend_status` `vm_audit_list` `vm_privilege_status` `vm_privilege_elevate`），每个工具 schema 中 `purpose` **必填**（1–120 字）。
- 验证：Node 测试脚本作 MCP 客户端跑 initialize/tools/list/tools/call 全链路；DSH 侧可选：配置型 bundle 挂 `@deepseek-ai/dsh-mcp-client`（stdio command=vmbridge）供「只装 MCP 不装插件」的场景。

## 7. DSH 插件通道

### 7.1 包结构与分发

- `@local/dsh-vm-bridge`（bundle，cordis.patch.yml 插入 Host row `vm-bridge` + Client 模块）；按既有约定安装只走 `plugin_manager install_bundle`（target=本目录绝对路径），验证按 convention-dsh 四步（list_plugins→SSE graph→inspect provider）。
- Kernel 定位：Config `kernelPath`（默认 `plugin/bin/vmbridge.exe`，可指向外部构建产物）；M0 起二进制随包分发。
- 插件 `Config`：`backend`（默认 hyperv）、`sandboxOnly`、`imagesDir`、`defaultSandboxTtlHours`、`kernelPath`、`streamPort?`；Config schema 经 `Config.listConfigs` 校验后写。

### 7.2 Host 半边

- **工具注册**（`ctx.tools.register`，普通对象定义，不 import @deepseek-ai 包）：§6 同名 20 个工具（含 `vm_privilege_*`）。执行时从工具执行上下文取当前会话 id 作为 `--session`；spawn `vmbridge <cmd> --json` 解析输出。
- **purpose 强制**：工具入口校验非空（≤120 字），随调用写入 audit；工具结果 JSON 尾部附 `purpose` 回显。
- **授权交互**：`vm_auth_request` → pending 请求落库 → Host `ctx.sessionProjections` 单元 `vmBridge` 携带 `pendingAuthRequests` → Client 卡片渲染「允许一次/允许到 HH:mm/拒绝」按钮 → 经 slash 命令/Remote 回 Host 落 grant。参考 dsh-exec-privilege 的专用确认流模式。
- **sessionProjections `vmBridge`**：state 含 `bySession{vms:[{id,name,state,disposition,expireAt,backend}],presets:摘要计数,pendingAuthRequests}`；`wire.view` 输出已计算摘要 → 客户端 `useProjection`；跨会话监视页读 `ctx.sessions.list` 的 `projectionsBySession`（沿用 dsh-visible-sleep 的成熟路径）。
- **webServer**：`register(route '/vm-bridge/screenshot/<vmId>.png')`（带 `connection.requestRejection` cookie 校验）+ `registerUpgrade('/vm-bridge/stream')` WebSocket 代理 kernel `screen stream`；监视页实时画面走它。
- **凭据**：远程后端凭据经 `ctx.credentials` 存取；设置页录入。
- **slash 命令**：`/vm`（打开 VM 管理页）、`/vm-backend`（打开后端设置）、`/vm-grant`（打开授权页）。
- **定时**：`ctx.timer.interval` 周期触发 `vmbridge janitor` + 投影刷新（含沙箱到期事件）。
- **可选 systemPrompt 小节**：一段 ≤80 词的固定文本（当前后端能力摘要 + 预设查询提示），控制 token 成本并按 tool-design 原则不与工具描述重复。

### 7.3 AI 工具清单（含需求 8 的 purpose）

| 工具 | 关键参数 | 说明 |
|---|---|---|
| `vm_create` | name, preset?, disposition, expire_at?, cpu?, mem?, **purpose*** | 创建（沙箱需 expire_at） |
| `vm_list` / `vm_get` | 筛选项同 CLI / id, **purpose*** | 会话作用域查询 |
| `vm_start` `vm_stop` `vm_shutdown` `vm_delete` `vm_configure` `vm_snapshot` | id + 各参数, **purpose*** | 生命周期 |
| `vm_screen_capture` | id, max_w?, **purpose*** | 返回 PNG 路径+缩略图（DSH 卡片内显示） |
| `vm_input_send` | id, 动作(mouse/text/key/combo), **purpose*** | 键鼠注入 |
| `vm_connect_info` | id, **purpose*** | RDP/VNC/noVNC 连接信息 |
| `vm_preset_query` / `vm_preset_get` | 8 筛选项 / id, **purpose*** | 预设查询 |
| `vm_preset_register` | from_vm, id, title, summary, detail, ... , **purpose*** | 封盘登记（需用户确认卡片） |
| `vm_auth_request` | to_session?, vm_id?, until?, **purpose*** | 跨会话授权申请（用户确认） |
| `vm_backend_status` / `vm_audit_list` | **purpose*** | 后端能力/审计查询 |
| `vm_privilege_status` / `vm_privilege_elevate` | mode?, op_ref?, **purpose*** | 权限预检结果与可选提权方式；AI 抉择后显式提权重试（§5.9） |

所有 `purpose*` 必填、超长拒绝；结果错误码与 CLI 一致。

### 7.4 Client 半边（插槽映射，全部基于本机实测的 Slot 树）

| UI 面 | 插槽 | 内容 |
|---|---|---|
| 左侧栏入口 | `sidebar.panellist` | 「虚拟机」入口（选定图标）→ `main` 面板 key `vm-bridge` |
| 主面板页面 | `main`（key=vm-bridge） | 顶部 tab：监视 / 虚拟机列表 / 预设磁盘 / 后端设置 / 授权 / 审计 |
| 右侧栏快览 | `sidebar.right.pane.tab` | 本会话 VM 状态卡片（含沙箱倒计时定宽槽位） |
| 标题栏入口 | `conversation.session.header.utilities` | VM 计数小按钮（沿用 visible-sleep 模式） |
| 工具调用卡片 | `tool.call.toolview`（key=各 vm_* 工具名） | VM 线条图标 + **purpose 高亮** + 结果摘要/截图缩略图 |
| 会话菜单 | `sidebar.workspaces.session.menu.item` | （可选）会话菜单「查看其虚拟机」（跳授权） |
| bundle 配置页 | `plugins.bundle.config`（key=@local/dsh-vm-bridge） | kernelPath 等基础配置 |
| 首启引导 | `plugins.bundle.activation`（key=@local/dsh-vm-bridge） | 安装后引导文案 → 后端选择向导 |

- 渲染纪律：全部走 `ctx.locale` 字典；样式只引用 `--dsw-alias-*` 主题 token；实时数值定宽 + `---` 占位；React 来自浏览器模块表，不重复安装；页面组件放 `main` 面板而非 iframe。

### 7.5 页面设计（含"需要扩充"部分）

1. **监视页**：当前会话 VM 网格卡片——实时缩略图（WS 流或最近 capture）、状态灯、沙箱剩余时间、后端徽标；点击进单机详情（画面大图 + 最近操作）。
2. **虚拟机列表与管理**：分「我的 / 全部（含授权标记）/ 沙箱」筛选；行操作 start/pause/stop/delete/connect/续期；跨会话 VM 只读展示授权来源。
3. **预设磁盘**：卡片列表（筛选器同 CLI 8 项）+ 详情抽屉（title/summary/detail/os/tags/大小/版本/引用数）；「从虚拟机封盘」入口（走确认卡片）；删除保护提示。
4. **后端设置**：当前后端 + 能力矩阵 + 权限级别/提权方式（§5.9）可视化；换后端向导（= setup，含 Hyper-V Administrators 组成员一次性授权选项）；远程主机与凭据管理（credentials 桥接）；镜像目录、清扫周期、默认沙箱 TTL；sandbox-only 开关提示。
5. **授权管理**：grants 列表（谁授权谁、对象、到期）、撤销按钮、待确认请求处理（AI 发起 `vm_auth_request` 后在此/卡片放行）。
6. **操作审计**：时间线表（会话、VM、操作、purpose、结果），按会话/VM 筛选——需求 8 的用户侧呈现。

### 7.6 工具卡片与图标（需求 8、9）

- `tool.call.toolview` 为每个 `vm_*` 工具注册自定义视图：卡片头部为**选定的 VM 线条图标（inline SVG，currentColor）+ 工具名 + purpose 文本**；`vm_screen_capture` 卡片直接内嵌截图缩略图；`vm_create` 显示配置摘要与沙箱到期。
- 插件/bundle 行图标：同一设计的独立 SVG 文件（`plugin/icon.svg`，36×36）。
- 候选与选择见 §8。

### 7.7 i18n（需求 10，插件侧）

- `locale/zh-CN.json`、`en-US.json` 起步，key 全覆盖（页面、卡片、右栏、命令、`meta.title/description`）；实现期写 key 对齐校验脚本（两语言缺键即测试失败），后续语言按 `locale.register` 直接加字典。
- 工具 schema（模型面向）**英文**、`purpose` 由 AI 按当前对话语言填写（给用户看）；UI 文案完全本地化——此分工列为决策点（§13-D4）。

## 8. 图标候选（需求 9，已画好待选）

文件在 `design/icon-candidates/`（36×36、2px 圆头线条、透明底、中性蓝 `#4a7fa8`，与 dsh-job-terminal 图标同一语言；合预览 `preview.svg`）：

| 候选 | 文件 | 语义 |
|---|---|---|
| A 屏幕播放 | `icon-a-screen-play.svg` | 显示器+播放三角：「运行虚拟机」 |
| B 层叠窗口 | `icon-b-layered-windows.svg` | 屏内三层叠窗：「虚拟化/多实例」 |
| C 机架窗口 | `icon-c-rack-window.svg` | 机架+窗口格+状态点：「宿主机/机架」 |
| D 屏幕光标 | `icon-d-monitor-cursor.svg` | 屏+鼠标指针+输入线：「画面+键鼠操控」 |

✅ **已选定（2026-12-14）：B 层叠窗口**——插件行、工具卡片、侧栏入口统一使用；inline 版本描边改 `currentColor` 以适配明暗主题；A/C/D 保留在 `design/icon-candidates/` 备查。

## 9. 里程碑与验证

| 里程碑 | 内容 | 验证标准 |
|---|---|---|
| M0 | 环境探测（MSVC/MinGW、本机 Hyper-V/VBox/VMware 可用性）；Kernel 骨架、CLI 分发、JSON/错误码、SQLite、mock 后端、doctest+CTest；**令牌级别探测 + 权限声明框架 + `PERMISSION_INSUFFICIENT`**（mock 验证） | `vmbridge version/backend list/privilege status` JSON 正确；mock `vm create→list→get` 往返；ctest 全绿 |
| M1 | 会话作用域 + grants + 审计 + 沙箱生命周期（mock 上）；Hyper-V 权限预检 + `uac-self` 单次自提权重试 + setup 组成员授权选项；`janitor` | 隔离/授权/到期清扫单测含负例（NO_GRANT、SANDBOX_ONLY）；提权往返实测（无权限→PERMISSION_INSUFFICIENT→elevate→成功） |
| M2 | 预设磁盘：登记/导入/8 项筛选/只读 ACL+hash/差分盘工厂（mock + Hyper-V VHDX） | 筛选 SQL 单测；只读与差分盘真机验证（Hyper-V 可用时） |
| M3 | 画面/键鼠：RFB 客户端（对 mock 的测试 RFB 源）+ Hyper-V 缩略图 + 各后端 screenshot 路线 | RFB 往返单测；mock `screen capture`/`input send` 全链路 |
| M4 | `vmbridge mcp`（initialize/tools/ping）+ MCP 客户端测试脚本 | stdio 全链路脚本通过；purpose 必填生效 |
| M5 | DSH 插件 Host 半边：工具 20 个（含 vm_privilege_*）+ purpose + 投影 + janitor 定时 + credentials；`delegate` 提权桥接 dsh-exec-privilege（先实测其 worker/subprocess 桥接面，不可行回退 uac-self 并说明） | install_bundle→list_plugins active→新会话 `vm_list` 实测；convention-dsh 四步；delegate 桥接往返或回退说明 |
| M6 | DSH 插件 Client 半边：main 页面 ×6、侧栏/右栏/工具卡片、图标、zh-CN/en-US i18n | inspect provider 自检 + slots 注册验证 + key 对齐测试；像素留用户目视（无浏览器控制） |
| M7 | 其余后端：VBox → VMware → QEMU(本机/远程) → PVE → Hyper-V 远程 → Windows Sandbox + sandbox-only 模式（Windows Sandbox 所需权限实测后写入 §5.7） | 每后端 `backend test` + 真机 smoke（按用户环境逐台验证） |
| M8 | guest-agent 增强（预设盘内置，补 Hyper-V/VMware 高清截图+键鼠）；文档 DETAIL.md、LICENSE、gh 建仓、完整交付报告 | agent 截图/键鼠/exec 真机验证；GitHub license 识别 LGPL-3.0 |

依赖关系：M0→M1→M2→M3→M4→M5→M6 为主线；M7 各后端相互独立可在 M3 后并行插入；M8 最后。真机后端按「本机装了什么」探测结果排优先级，未安装的后端只验收 `backend test` 的诊断路径。

## 10. 测试策略

- **C++**：doctest 单测（作用域/授权/清扫/筛选/RFB 协议帧解析）+ mock 后端集成测试（全命令往返）；ctest 一键。
- **插件**：按 convention-dsh 自检——`node --check`、SVG/JSON 解析、node:test（假 `window.__ModuleLoader__` + React/ctx 桩）+ jsdom 渲染测试；`__internals` 导出纯逻辑。
- **i18n**：两语言 key 对齐脚本。
- **MCP**：客户端脚本回归（协议双版本）。
- 每次改代码后按既有坑避免：编译与测试分命令跑；`pwsh` 传参整体加引号；commit 信息不含英文双引号。

## 11. 风险与降级

| 风险 | 影响 | 对策 |
|---|---|---|
| 本机后端可用性未知（无 QEMU 实测记录；Hyper-V/VBox/VMware 未探测） | 真机验证受阻 | M0 先探测；mock 后端保证全链路可开发可 CI；真机按环境逐台验收 |
| Hyper-V 原生无键鼠/高清截图 | 交互能力受限 | 缩略图兜底 + RDP + M8 guest-agent（预设盘预装，主场景全覆盖）；能力矩阵如实展示 |
| Windows Sandbox 无控制 API | 仅生命周期 | 模式限定 sandbox-only；screen/input 返回明确 UNSUPPORTED |
| C++ 工具链 | 构建受阻 | MSVC 优先、MinGW-w64（GCC 16.2，本机已验证 C++20）兜底 |
| MCP 协议演进 | 兼容性 | 只实现 initialize/tools/ping 稳定集，双版本声明 |
| DSH 0.2.2-rc.5 slot/Remote 变动 | UI 断裂 | 实现期逐一 `Slots.listSubTree` 复核；convention-dsh 验证四步；遮蔽类改动不采用（本组件全走新增座位） |
| 单二进制体积/构建时长 | 分发 | vendored 依赖仅 2 个（nlohmann、SQLite）；kernel 不做 P2P 大文件；镜像不随 git |
| 每次操作弹 UAC 打断 | 高频沙箱操作体验差 | setup 向导推荐一次性加入 Hyper-V Administrators 组；DSH 模式优先 delegate；audit 记录提权路径 |

## 12. 非目标（本期不做）

- Linux 宿主/KVM 后端（接口已留 `IBackend` 扩展位）。
- 嵌入完整 noVNC/RDP 客户端实现（`connect info` 交系统客户端，noVNC 内嵌仅评估）。
- 虚拟机集群/多后端并发混用（单激活后端 + 可切换，符合需求 5）。
- 修改 DSH 内置页面（全部走新增座位，不遮蔽内置条目）。
- 提权常驻 broker/服务（本期仅「单次 UAC 自提权 + 安装期组成员授权」两种方式；常驻 broker 留作后续扩展）。

## 13. 待确认决策点

- **D1 总体**：**待最终批准**。2026-12-14 已按用户补充意见修订：新增 §5.9 权限预检与提权（操作前检查权限，不足立即返回并交给 AI 抉择提权方式）。
- **D2 图标**：✅ 已定（2026-12-14）——**B 层叠窗口**。
- **D3 位置与命名**：✅ 已定案（随建仓）——`dsh-vm-bridge`（内核 `vmbridge`），根目录 `D:\DSH-PluginDEV\Sandbox`，GitHub `HiBer2007/dsh-vm-bridge` 已建立。
- **D4 工具语言**：✅ 已定（2026-12-14）——工具 schema 英文（模型面向），`purpose` 由 AI 按当前对话语言填写。
- **D5 MCP 实现**：✅ 已定（2026-12-14）——Kernel 内实现 `vmbridge mcp`。
- **D6 里程碑微调**：M7 后端顺序按本机实际安装情况调整；批准后先跑 M0 环境探测再回报顺序建议。

## 14. 确认后的执行顺序

1. 建目标与任务清单（todo）→ M0 环境探测（工具链、Hyper-V/VBox/VMware/QE 现状）并回报 D6 排序建议。
2. 按 §9 逐里程碑推进：每里程碑完成即验证（ctest/安装/inspect），验证不过不进入下一个。
3. M5 起按 convention-dsh 安装验证插件；M6 后请用户目视确认 UI（无浏览器控制的既定边界）。
4. 全部完成后交付：PLAN 勾销 + DETAIL.md + gh 仓库 + 遗留项清单。

## 15. 实施进度（随里程碑更新）

| 里程碑 | 状态 | 验证证据 |
|---|---|---|
| M0 | ✅ 2026-12-14 | 38 项 doctest 全绿 + 31 项 CLI 契约检查全绿（`ctest --test-dir kernel/build`，2/2 passed）；`version`/`backend list`/`privilege status` JSON 正确；mock `create→list→get→start→configure→delete` 往返；`PERMISSION_INSUFFICIENT` 全链路实测；非 ASCII 参数（中文 purpose）宽字符命令行往返实测 |
| M1 | ✅ 2026-12-14 | 47 项 doctest 全绿 + 49 项 CLI 契约检查全绿（ctest 2/2）；跨会话授权 grant/revoke/过期/仅属主可授；沙箱 janitor（dry-run/幂等/跨属主/惰性清扫/过期授权清理）；**真实 UAC 自提权往返**：模拟非管理员 → `PERMISSION_INSUFFICIENT` + `op_ref` → `privilege elevate --mode uac-self` → 提升后的子进程在仍要求 admin 的 mock 上成功建机（证明子进程真有管理员令牌），op_ref 一次性 |
| M2 | ✅ 2026-12-14 | 62 项 doctest 全绿 + 60 项 CLI 契约检查全绿（ctest 2/2）；登记元数据聚合校验（PRESET_REQUIRED_FIELDS 列出全部缺失项）、8 维筛选、SHA-256 校验、只读属性 + DENY ACE、差分盘子盘、被引用时拒删、封盘需 --yes、**篡改镜像被拒**（即使解除保护也因摘要不符返回 PRESET_INTEGRITY_FAILED） |
| M3 | ✅ 2026-12-14 | 75 项 doctest 全绿 + 69 项 CLI 契约检查全绿（ctest 2/2）；自实现 RFB 3.8 客户端（握手/SetPixelFormat/SetEncodings/Raw 解码/PointerEvent/KeyEvent），进程内测试 RFB 服务端做真实 TCP 往返；`screen capture` 产出合法 PNG（签名+IHDR 尺寸校验）、`screen stream` 多帧、`input send` 指针/点击/滚轮/文本/组合键、`connect info`；键鼠注入由服务端记录验证（含 shift 大写与 ctrl+s 修饰键顺序） |
| M4 | ✅ 2026-12-14 | 83 项 doctest 全绿 + 70 项 CLI 契约检查 + 26 项 MCP 客户端检查全绿（ctest 3/3）；`vmbridge mcp` 在 Kernel 内实现（stdio JSON-RPC 2.0，协议版本 2025-06-18/2025-03-26/2024-11-05 协商），20 个 `vm_*` 工具与 CLI 同构（参数→argv 复用同一 dispatch），`purpose` schema 必填 + 服务端二次校验，工具失败以 `isError` 结果返回（携带 `error.code`/`op_ref`），未知工具/方法为 JSON-RPC 协议错误；Node 客户端实测：初始化/列工具/增删启停/截图/输入/审计/预设/权限/错误路径/**双会话隔离** |
| M5 | ✅ 2026-12-14 | 7 项 Node 测试全绿（含**与内核 MCP 目录的漂移比对**、真实工具调用打到 mock、投影折叠、参数翻译、命令/路由注册）；`install_bundle` → `application: applied`，`include:vm-bridge` 行 `fiberPhase: active`；宿主工具目录实测出现全部 **20 个 `vm_*` 工具**；`/vm-bridge/state` 与 `/vm-bridge/screenshot` 已挂载并对无 Cookie 请求返回 401（浏览器鉴权由 `connection.requestRejection` 把关）；沙箱 janitor 定时器与 `/vm`、`/vm-backend`、`/vm-grant` 命令已注册 |
| M6 | ✅ 2026-12-14 | 12 项渲染测试全绿（react-dom/server：标记、沙箱倒计时定宽槽位与 `---` 占位、无画面后端的降级文案、常规机不显示弃用、6 个页签各自的行/空态、后端能力矩阵、授权与审计、格式化器边界）；**实机座位验证**：`cordis_inspect_query`(client `VmBridge`) 返回 `main` 槽含 `key: "vm-bridge"`、`sidebar.panellist` 含 `id: "vm-bridge"`（order 15，位于 schedules 与 docwrite 之间），6 页签与三条路由在册；`npm install` 后 `install_bundle` → `application: applied` 无告警 |
| M7 | ✅ 2026-12-16（后端全部落地；Hyper-V 待在可用主机补实测） | 7 个后端全部为真实实现、无探测桩；VMware 17.6.4、VirtualBox 7.2.24、QEMU 11.1.4 真机 smoke 全通过；PVE 用 fake HTTPS API + VNC WebSocket 服务完成全链路测试；Windows Sandbox 仍只有替身覆盖（本机家庭版无功能）；Hyper-V 只有实现与不可用诊断路径（本机无 `vmms`/模块）。详见下方 M7 收尾记录 |
| M8 | 🔶 2026-12-16（主体完成，部分真机验收待补） | 已落地 `vmbr-agent` + host client/CLI、VM 快照（mock/QEMU/VMware/VirtualBox/PVE/Hyper-V）、Hyper-V WMI 画面/键鼠与远程路径、VirtualBox 条件 VNC 扩展支持、QEMU over SSH 远程模式、PVE noVNC 票据 / `import_from` / 本地预设 multipart 上传+import-from+清理、插件后端设置向导/凭据录入、WebSocket 实时画面、CLI delegate 回退、`plugin/docs/DETAIL.md`。验证：unit 125/1155、9 项非 UAC CTest 全部通过、agent_smoke / agent_host_smoke、插件 28/28；真实 Hyper-V/PVE/SSH/VNC extpack 仍待补验。详见文末 M8 续作记录 |

**M0 环境探测结论（决定 M7 顺序）**：CMake 4.4.3 / Ninja 1.13.2 / MSVC VS2026 / MinGW GCC 16.2 均可用（选 MinGW+Ninja 为主构建，MSVC 兼容）；Hyper-V（vmms 运行中）与 Windows Sandbox 存在，**VirtualBox / VMware / QEMU 未安装，PVE 宿主 IP 待用户提供**。故 M7 顺序调整为：**Hyper-V → Windows Sandbox+sandbox-only → QEMU（需先安装）→ PVE（待提供宿主地址）→ VirtualBox → VMware**；未安装的后端只验收 `backend test` 诊断路径，并在交付报告标注。

**M7 续作环境（2026-12-15，工作区 `C:\Users\bob_2\Desktop\dsh-vm`）**：本机为 Windows 11 家庭版（10.0.26200），不含 `Containers-DisposableClientVM` 可选功能，`WindowsSandbox.exe` 不存在，因此 Windows Sandbox 只能做配置生成与失败路径的单元测试；QEMU 未安装且外网下载速度约 20 KB/s（197 MB 安装包约需 3 小时，已中止），故 QEMU 后端用 fake qemu-img / fake qemu-system（真实 RFB 测试服务端 + 最小 QMP 服务）做端到端验证。另探测到本机实际装有 VMware Workstation 17.6.4（`vmrun.exe` 位于 `C:\Program Files (x86)\VMware\VMware Workstation`，VMAuthdService 等运行中，`backend list` 报 available），与用户描述的“没有 VMware 环境”不一致，列为下一轮 D6 排序的候选；WSL2 Ubuntu 24.04 存在但无 sudo 免密且镜像下载较慢，未使用；Docker CLI 存在但 daemon 未启动。环境探测结论：本轮优先完成不依赖 Hyper-V/VMware 的 **Windows Sandbox + QEMU** 两个后端。

**M7 横切修正（本轮）**：新增稳定错误码 `BACKEND_UNAVAILABLE`（后端已实现但宿主缺少软件/功能时立即返回，附 `reason`）；`VmSpec` 增加 `disposition` 让后端拒绝不支持的实例类型；`vm create --extra` 复用为后端开关（QEMU: `whpx`/`virtio`，Windows Sandbox: `vgpu`）；`vm delete` 与 janitor 在成功后一并清理 `images\vms\<id>` 的预设子盘；detached 进程改用 `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` 只继承 NUL/日志句柄，避免 QEMU/Windows Sandbox 子进程持有 CLI/MCP 父进程的 stdout 管道导致调用方挂起（含回归测试）；QMP 读取跳过事件行并保留跨包缓冲；修复 MSVC 下 `Paths` 前向声明 class/struct 不一致导致的链接失败。

**M0 已落地的横切设计**（后续里程碑复用）：统一 JSON 信封与稳定错误码、`--session` 会话作用域与 `NO_GRANT`、权限预检 `PERMISSION_INSUFFICIENT`（含 uac-self/delegate/group 三种选项）、审计表 `privilege` 字段、i18n 资源加载与 `--lang`、backend 能力声明与 `implemented` 标志（未实现的后端诚实拒绝而非假装可用）、mock 后端作为 CI/开发基线。

**实施偏差（记录在案）**：
1. **M5 的 credentials 桥接顺延到 M7**：远程后端（Hyper-V 远程 / QEMU over SSH / PVE API Token）到 M7 才有消费者，先落 `ctx.credentials` 存取只会产生无消费者的死代码。M7 实现远程后端时一并接入，届时补齐凭据页。
2. **M5 的帧流仍走轮询**：`/vm-bridge/screenshot` 已提供单帧 PNG；WebSocket 实时流推迟到 M6 与监视页一起做（避免先写一个没有消费者的 WS 路由）。
3. **M5 的 delegate 走 `ctx.shell` 而非 exec-privilege 私有接口**：exec-privilege 替换的正是 `ctx.shell` 提供者，因此把重放交给 `ctx.shell.execute()` 即可在该选择器选定提权级别时以提权令牌运行内核；未引入对 `execPrivilege` 私有服务的依赖。缺 shell 执行器时明确返回 `DELEGATE_UNAVAILABLE` 并提示改用 `uac-self`。
4. **M6 的工具卡片未做自定义渲染**：需求 8「purpose 显示于工具调用」已由默认工具卡片满足——`purpose` 是每个工具的必填参数，卡片会列出全部参数。`tool.call.toolview` 是 `shadows-shipped-ui` 的键控槽且其 props 契约未公开，贸然替换有把内置卡片渲染弄坏的风险；等有明确需求再按官方约定复刻。
5. **M6 的实时画面用轮询而非 WebSocket**：监视页每 5 秒拉 `/vm-bridge/state` 并刷新 `/vm-bridge/screenshot`（`?t=` 去缓存），已满足「监视页能看画面」；WebSocket 帧流留待真正需要更高帧率时再引入，避免先造一个没有消费者的升级握手。
6. **M7 的 Windows Sandbox 未在真机启动**：本机为 Windows 11 家庭版，没有 Windows Sandbox 可选功能；后端按文档实现 `.wsb`/映射/启动/跟踪/销毁并用测试替身覆盖，启动成功路径与真实桌面交互需在 Pro/Enterprise/Education 宿主机补验。
7. **M7 的 QEMU 未用真实二进制验收**（已解决）：后续经清华 TUNA 镜像安装 MSYS2 QEMU 11.1.4 并真机实测；见下方 M7 收尾记录。真实测试发现并修复了 `-display none` 与 `-vnc` 组合以及 RFB pixel-format 字节序问题。

### M7 收尾记录（2026-12-16，工作区 `C:\Users\bob_2\Desktop\dsh-vm`）

**环境**：本机 Windows 11 家庭版 10.0.26200；没有 `vmms`、Hyper-V PowerShell 模块或 Windows Sandbox 可选功能。本轮通过清华 TUNA：

* MSYS2 已安装于 `C:\msys64`，`C:\msys64\ucrt64\bin` 提供 QEMU **11.1.4**（`qemu-system-x86_64.exe`、`qemu-img.exe`）；TUNA 配置写入 pacman 镜像。
* VirtualBox **7.2.24r175303** 从 TUNA 下载（Oracle 签名校验通过）并以 `--silent --ignore-reboot` 安装；`VBoxManage.exe` 位于 `C:\Program Files\Oracle\VirtualBox`。其 7.2.24 安装不含 VRDE VNC 扩展包，因此实现改用 `controlvm screenshotpng` + WIC 解码截图、`keyboardputstring`/`keyboardputscancode` 键盘注入，并诚实声明 `input: keyboard`、`remote_connect: false`；鼠标/远程连接返回 `BACKEND_UNSUPPORTED`。
* VMware Workstation **17.6.4** 原本已安装，真机验证通过。

**后端实现与验证**：

| 后端 | 实现要点 | 本轮验证 |
|---|---|---|
| VMware | VMX 生成、vmrun 电源、内嵌 loopback VNC、vdisk 磁盘、独立 VMDK 预设拷贝 | 真机 `vmware_smoke.ps1` 全部通过（含 `--extra guest_os=windows11-64`、截图 720×400 PNG、输入、暂停/恢复/停止、预设封盘/子盘启动/删除） |
| VirtualBox | VBoxManage 生命周期、VDI 差分介质、screenshotpng + WIC 解码、键盘 scancode、预设 VDI 重新分配 UUID | 真机 `virtualbox_smoke.ps1` 全部通过（含 `--extra ostype=Windows11_64`、截图、键盘文本/按键/组合键、鼠标与远程拒绝、暂停/停止、预设封盘/差分盘启动/删除） |
| QEMU | qcow2/backing、VNC/RFB、QMP、预设封盘；修复 RFB pixel-format max 字段为网络字节序；移除与 `-vnc` 冲突的 `-display none`；QMP 跨包缓冲并跳过事件 | 真机 `qemu_real_smoke.ps1` 全部通过（QEMU 11.1.4，截图 720×400 PNG、输入、QMP 暂停/恢复、停止/删除、qcow2 封盘 + backing 子盘启动/截图/删除）；fake-QEMU 测试继续通过 |
| PVE | WinHTTP REST（API Token）、DPAPI `credentials.dat`、任务轮询、状态映射、`--extra template`、multipart 上传 `content=import` + `import-from`；WinHTTP WebSocket 作为新的 `rfb::Transport` 承载 VNC | `pve_fake_smoke.ps1` 全部通过：setup/Token 不落明文、backend test、创建、配置/扩容、启动、noVNC URL、WebSocket RFB 截图、输入、暂停/恢复、关机、删除、本地预设上传（字节 SHA-256 校验）→ `scsi0=...import-from=...` → 临时 import 卷清理。**没有真实 PVE 集群可用于测试** |
| Hyper-V | PowerShell 5.1 脚本 + `Invoke-Command` 远程包装；生命周期/配置/VHDX 差分/预设导出；能力 `screenshot:none`、`input:none`、`connect_info=vmconnect` | 本机无 `vmms`/模块，仅验证 `backend list/test` 报告不可用及诊断原因；**未在 Hyper-V 主机真机验证**，远程模式亦未验证 |
| Windows Sandbox | 上一轮实现保持不变 | 仍仅替身/单测覆盖；家庭版无该可选功能 |

**横切修复**：

* RFB `kPixelFormat` 的 red/green/blue max 字段改为网络字节序（`0x00FF` 而非 `0xFF00`）；真实 QEMU 只有在修正后才能返回 framebuffer update。
* `run_process` 改为并发线程读取 stdout/stderr（`std::thread`）后再等待进程；修复 `VBoxManage showvminfo --machinereadable` 输出超过 4096 字节管道缓冲区导致的死锁。
* `--extra` 支持 `key=value`（布尔值转 JSON bool）；插件 `vm_create` 增加 `extra` 对象并展平为重复 `--extra key=value` 参数。
* 新增 `util/credentials`（DPAPI + `credentials.dat`）、`util/png::read_png`（WIC）、`rfb::Transport` 抽象与 `rfb::Client::attach`。
* CTest 新增 `pve_fake_smoke`、`vmware_smoke`、`qemu_real_smoke`、`virtualbox_smoke`；每个真机 smoke 在对应软件缺失时以 SKIP 退出 0。

**仍未完成/边界**：Hyper-V 真机与远程验证；真实 PVE 集群验证；Windows Sandbox 真机启动；VirtualBox 鼠标注入/远程控制台（需 VNC 扩展包或 Guest Additions）；QEMU 远程 SSH 隧道；M8 guest-agent 增强。

### M8 续作记录（2026-12-16，全部代码已写入；下列真机/外部条件项仍待补验）

**已写入并验证的功能**

1. **VM 快照**：`vm snapshot create/list/restore/delete`，统一 `SnapshotInfo`/审计/权限门/错误码；mock、QEMU（QMP HMP savevm/loadvm/delvm/info snapshots）、VMware（vmrun）、VirtualBox（VBoxManage snapshot）、PVE（snapshot API + UPID）、Hyper-V（Checkpoint/Get-VMRestore/Remove）均有实现；Windows Sandbox 保持不支持。QEMU/VMware/VirtualBox 真实 smoke 和 PVE fake 均通过；Hyper-V 仅静态/单测。
2. **M8 guest-agent**：新增独立 `vmbr-agent.exe`（`kernel/src/agent/`，Winsock/GDI/WIC/Win32，HTTP API：`/health /info /screen /input /exec /upload /download`，Bearer token，默认 127.0.0.1，64 MiB 上传/4 MiB exec 输出/1 MiB JSON 限制），安装脚本会 staging 配置与 CurrentUser DPAPI token，可注册登录任务或 Startup 快捷方式；`agent_smoke` 24 项通过。Host 侧 `src/agent/client.cpp` 用 DPAPI 的 `guest_agent.token` 与 VM 的 `extra.guest_agent`（或 `guest_agent.endpoint` meta）解析端点，支持 `guest info/exec/upload/download`，并让 `screen capture`/`screen stream`/`input send` 在配置了 agent 的 VM 上优先走 guest；`agent_host_smoke` 通过。当前交互桌面截图实测 5120×1600 PNG。真实键鼠点击注入和计划任务注册分支未在开发者桌面/真实 VM 中执行。
3. **Hyper-V 原生画面/键鼠**：WMI v2 `GetVirtualSystemThumbnailImage` RGB565→BGRA 截图，`Msvm_Keyboard`/`Msvm_SyntheticMouse` 文本、按键、组合键、鼠标移动/点击/滚轮；纯函数单测、PowerShell 语法解析通过。远程 endpoint 使用远端 `C:\ProgramData\vmbridge` 目录（`hyperv.root` 可覆盖）、远程禁用本地预设。**无 Hyper-V 主机可实测**；远程大截图 base64 经 WinRM 可能受 `MaxEnvelopeSizekb` 限制。
4. **VirtualBox 条件 VNC 扩展**：解析 `VBoxManage list extpacks`，检测到可用 VNC 扩展时新 VM 自动加 VRDE VNC（loopback），能力切换为 `input:full`/`remote_connect:true`；未检测到时保留 `screenshotpng`+键盘且鼠标/远程明确拒绝。本机 7.2.24 无 VNC 扩展，扩展路径仅有解析单测 + fake VBoxManage 命令验证，未真机跑 VRDE。
5. **QEMU over SSH**：`setup --backend qemu --endpoint user@host[:port]`（也接受 `ssh://`、IPv6）；本地 `ssh.exe` 双端口转发远程 VNC/QMP；远程 `qemu-img create`、QEMU 后台启动、QMP 状态/暂停/停止、快照、configure 扩容、destroy；远程禁用本地预设与 ISO 本地路径、禁用 WHPX；fake SSH 端到端跑通 create→start→screen→input→pause/resume→snapshot→stop→configure→restart→delete（真实 QEMU 11.1.4 进程在本地假 SSH 后方）。真实远端主机/真实 OpenSSH 认证未实测。
6. **PVE 连接票据**：运行中 VM 的 `connect_info` 返回 vncproxy ticket、port、password、`websocket_url` 与 PVE web noVNC URL；ticket/password 不落持久化/审计；停止的 VM 不调用 vncproxy。`--extra import_from=<pve-volume>` 将 PVE 节点上已有卷作为 `scsi0=...import-from=...` 创建；`--extra template=<vmid>` 增强为模板校验+linked clone+配置应用。**本地 `--preset` 已实现**：`setup --import-storage <storage>`（默认 `local`，需 Import 内容类型）配置导入存储；对 qcow2/vmdk/raw 预设文件以 winhttp 流式 multipart 上传 `content=import`，等待 UPID 任务后查 storage content 得到卷 id，创建 VM 时用 `scsi0=<storage>:0,import-from=<volid>`，创建成功后/失败回滚时尽力删除临时 import 卷；能力为 `sandbox_disks:true` / `preset_style:"import-volume"`（独立导入盘，不是 linked clone）。pve_fake_server 已实现 multipart 上传、content 列表与删除，pve_fake_smoke 新增“上传→scsi0 import-from→字节 SHA-256 校验→临时卷清空”检查。
7. **插件体验**：Backend 页新增可操作设置向导（后端列表、PVE endpoint/token/node/storage/bridge/insecure，Hyper-V endpoint，QEMU/VMware/VirtualBox endpoint；token 不进入 React state/响应，Host 清空 command/redacts token）；`POST /vm-bridge/backend/setup` 有鉴权+输入校验。监视页通过 `GET /vm-bridge/screenshot/stream` WebSocket（`registerUpgrade` + 依赖零的 `plugin/screenshot-stream.js` RFC6455 帧）推送 PNG，HTTP screenshot 仍作 fallback；Host/Render/stream 测试共 28 项通过。UI 交互未在真实浏览器中目视验证。
8. **CLI delegate 回退**：`privilege elevate --mode delegate` 不再抛占位错误；独立内核无 harness shell 时回退为一次 `uac-self` 并在输出 `requested_mode/fallback/note` 说明，DSH 插件自己的 delegate 路径保持原实现。
9. **文档**：新增 `plugin/docs/DETAIL.md` 和 `src/agent/README.md`，更新根 README、kernel README、plugin README、locale meta.detail。

**真机/外部依赖验收缺口（不是未写的占位，但需在合适环境补验）**

- Hyper-V 的 WMI 截图/键鼠、Checkpoint 快照与远程 WinRM 路径（本机 Home 无 `vmms`）。
- 真实 PVE 集群的 API/VNC/模板克隆/import_from；本地镜像 multipart 上传+导入已实现并通过 fake PVE 的字节级校验，但需要真实 PVE 的 `import` content 存储和 import-from 版本兼容性验证（PVE 8+ 新接口）。
- 真实 OpenSSH 远程 POSIX QEMU 主机（目前 fake SSH + 真实 QEMU 进程验证）；真实远端 `ssh.exe` 认证/首连/非默认 meta 根目录未实测。
- 安装 VNC 扩展包后的 VirtualBox VRDE/RFB 鼠标输入与远程控制台（本机无该扩展，未安装外部组件）。
- 真实 Hyper-V/VMware guest 内的 `vmbr-agent` 端口转发、真实鼠标/键盘点击注入（只做验证与安全 no-op 测过）和计划任务注册分支。
- Windows Sandbox 真机启动（本机家庭版无功能）；其无画面/键鼠/远程是平台边界而非占位。
- VMware 预设子盘仍为独立 VMDK 拷贝（copied-disk），未改为 linked clone（保留为设计偏差/后续项）。

### M8 续作：借鉴 DSH CUA animations 的虚拟反馈指针（2026-12-17）

调研本机 DSH 0.3.0-rc.2 的 `dsh-cua`、`dsh-cua-windows`、`dsh-cua-animations`：
Computer Use 的 Windows 输入是窗口消息（后台）或 `SendInput`（显式系统输入），
始终是单个系统指针，没有 pointerId/多指针注入协议。看似“多指针”的动画是
每个目标窗口一个 `FeedbackPointer`，Session id 作为 owner 集合决定它何时淡出；
同一窗口的多个 owner 共享同一个指针，多个窗口可各自显示指针。共享桌面不预留，
并发 Session 由调用方协调。

据此只借鉴可核实的部分，为 vm-bridge 增加**纯视觉虚拟反馈指针**：

- Host 在成功的 `vm_input_send`（move/click/wheel）后，从内核返回的 `events`
  中取最后一个指针事件，记录 `vm_id/x/y/gesture/updated_at/expires_at`；
  key/text/combo 不制造指针反馈。
- 每个 VM 预览一份指针（等价于 DSH 的每窗口一个 FeedbackPointer）；调用
  Session id 进入 owner 集合，多个 Session 可共享同一指针的可见期。新动作移动
  指针并刷新 30 秒停留；`session/event` 的 `turn/end` 与 `agent/disposed`
  只释放该 owner，仍有其他 owner 时保留。
- `/vm-bridge/state` 增加 `pointer_feedback` 快照；已有截图 WebSocket 增加
  `{ok:true,type:'pointer',vm,pointer}` 文本消息推送；`screenshot-stream.js`
  的 handle 暴露 `send()` 复用同一帧通道。
- Client 在 VM 缩略图上渲染 click-through 虚拟指针（不发输入），按 4:3
  `object-fit:contain` 的 letterbox 计算 guest 像素到预览位置的映射；点击/滚轮
  有环形反馈动画，`prefers-reduced-motion` 关闭动画；过期后由每秒的 now 重绘隐藏。
- 顺手修复插件/MCP 传 `double_click` 时内核未把 `double` 当开关（原会被解析为
  带值选项）的问题：`common_switch_names()` 加入 `double`，smoke 断言更新。

验证：插件 Host/Render/WebSocket 测试 **33/33** 通过，新增纯函数 owner 生命周期、
letterbox 坐标映射、handle 控制消息、真实 mock VM 输入→state pointer→turn/end
清理检查；kernel `vmbridge` 重建。明确不是多独立指针/多点触摸注入。

### GUI 与语言文件大重写（2026-12-17）

**问题盘点**：GUI 字典内联在 `plugin/client.js`，而 `plugin/locale/*.json`
里还躺着一份从未被加载的重复 GUI 键；上一轮加的 `setup.import_storage`
三个键只写进了后者，运行界面因此直接显示原始键名；`PresetTable` 表头
硬编码中文（英文界面不会切换）；`VmTable`/`AuditTab` 硬编码 `ID`/`VM`；
后端能力徽章是英文术语 `screenshot=full` 这类开发者口吻；内核 i18n 的
`label.*`/`milestone.*` 是无人引用的死键。

**GUI 重写**（`plugin/client.js` + `plugin/locale/*.json`）：

- 两份字典整体重写为面向用户的口吻：标签页改为 概览/虚拟机/预设磁盘/
  后端/跨会话共享/操作记录；状态用 已关机/运行中/已暂停/已休眠；
  `常规→持久`、`不弃用→长期保留`、`令牌→当前权限`、`剩余→剩余时间`。
- 空态从"没有数据"改为给出下一步动作；`--purpose` 语义改为"用途"。
- 能力徽章本地化（`cap.*` 键 + 是/否 替代 true/false），摘要同步本地化。
- 修正全部硬编码表头（`label.id/title/tags/vm`）；授权范围 `all` 也走字典。
- 监视页在存在虚拟反馈指针时显示一行提示，解释光标含义。
- `plugin/locale/*.json` 瘦身为 DSH 实际消费的 `meta`（标题/描述/详情
  文档），描述改为用户口吻；host 测试改为锁定"仅 meta、双语键对齐"。

**CLI 语言重写**（`kernel/res/i18n/{en,zh-CN}.json` + `builtin_help`）：

- `help.usage` 两语全部重写并按任务分组：快速上手/虚拟机/快照/画面与
  操作/客户机代理/磁盘共享与维护/其他，说明列由脚本统一对齐；中文版
  与英文版保持同样的命令记号（smoke 断言的 token 全部保留）。
- `builtin_help()` 的内置英文回退与 en.json 逐行同步（此前已过期，缺
  guest/connect info/--no-wipe 等）。
- 删除无人引用的 `label.*`/`milestone.*` 死键；`backend.*` 显示名保留，
  中文恢复 Windows 沙盒/Mock（仅用于测试）。

验证：插件 Host/Render/WebSocket 测试 **34/34** 通过（新增能力摘要纯函数
与表头键断言，修正 grant 范围断言）；kernel `unit`+`mcp_client` 通过；
手工核对 `help`/`--lang zh-CN` 输出对齐与全部 smoke token；未运行含
UAC 往返的 `cli_smoke`。

### 会话级虚拟机 GUI 与会话/逐操作后端选择（2026-12-17）

**需求**：顶部会话视图需要一块大的虚拟机 GUI（实时画面、监视、启停/暂停/
恢复/删除、直接鼠标点击与文字键盘输入）；右侧栏需要状态 + 实时预览；
对话区环境弹层需要虚拟机数、运行数、会话后端三条监视；Kernel、MCP、DSH
插件必须同时支持按会话选择默认后端，以及单次操作显式指定不同后端。

**Kernel**：

- 新增 `context.sessionBackendId()` 与 `globalBackendId()`，`backend(override)`
  按“显式操作覆盖 → 会话 meta → 全局 meta → 内置默认”解析，并在结果中
  返回来源 `override/session/global/default`；未知后端仍报 `INVALID_ARGUMENT`。
- 新增 `vmbridge backend use <id> [--backend <id>]` 与 `--clear`，仅修改调用
  会话的 `session_backend:<session>` meta；`status`、`backend list`、
  `backend status` 报告有效后端、来源、全局值与会话值。`vm create --backend`
  的逐次覆盖保持不变，已有 VM 继续使用自己记录的 backend。
- MCP 新增 `vm_backend_use`（`backend`/`clear` + 必填 `purpose`），工具总数
  21；`vm_list` 支持 `backend` 过滤，`vm_create.backend` 说明改为会话默认覆盖。

**Host（`plugin/index.js`）**：新增 `POST /vm-bridge/backend/use`（严格校验、
仅浏览器鉴权、调用 kernel `backend use`）；`/vm-bridge/state` 增加
`session_vms`（当前会话可见=自己的+被授权共享的）、`backend_source`、
`global_backend`、`session_backend`，新增 `compact=1` 轻量投影供会话 GUI
轮询；`/vm-bridge/action` 的 `input` 动作先经 `parseUiInput` 白名单转成
`input send` 参数，再记录虚拟反馈指针并广播，AI 工具与 GUI 共用同一审计
和权限路径。工具表、路由表与 MCP 保持漂移测试一致。

**Client（`plugin/client.js`）**：

- `createVmStore` 为每个会话共享一个 `useSyncExternalStore` 快照与轮询器，
  无订阅时停止轮询。
- `conversation.view` 新增大视图 `SessionVmView`（实时画面、当前会话 VM
  列表、后端选择/跟随全局、启停、暂停/恢复、关机、截图、删除、文字与
  回车/Esc/Tab 按键、画面点击/双击/右键转 guest 坐标输入）；仅会话可见
  VM，空态与未运行/暂停/不支持画面均有说明。
- `sidebar.right.pane.tab` 新增可发现、可打开的右侧状态/实时预览标签；
  `conversation.session.header.utilities` 新增 `running/total` 按钮；
  `conversation.session.panel.environment.row` 新增总数、运行数、会话后端
  三条监视行，不替换任何原生行，点击打开右侧标签。
- 中英字典同步补齐全部新文案，GUI 继续只用 DSH 主题 token。

**验证**：

- Kernel：`vmbridge_tests --no-version` **126/126、1172 assertions** 全通过；
  `tests/smoke.ps1` 的 CLI 会话 A/B 隔离、同会话显式覆盖、clear 场景通过；
  `tests/mcp-client.mjs` 的 21 工具与会话后端/显式覆盖端到端通过。
- 插件：Host/Render/WebSocket 测试 **45/45** 通过；新增输入白名单、会话后端
  路由、compact 投影、大视图/右侧栏/头部/环境行 SSR 与注册测试、鼠标坐标
  反算、加载失败/空态区分、会话共享选中等测试。
- 真实 DSH Desktop（临时 `mock` 会话后端 + 两台 sandbox VM，测试后完整恢复
  原 `%LOCALAPPDATA%\vmbridge`）：确认新视图页签/空态与实时大画面、
  mock 上暂停→恢复、右侧“虚拟机状态”标签的统计/预览/快捷操作、头部
  `running/total`、环境弹层三条实时监视、从右侧“跟随全局默认”后 VM 仍
  可预览/操作（会话全局默认 VMware，VM 自身仍 mock）、画面点击产生
  `input.send` move+click 审计、文字 `hello` + Enter 产生 `text` 审计。
  测试后 CLI 复核原全局 backend、0 VM、0 audit 已恢复。

**独立 UX 审查与修正**：运行中截图由独立 UX 审查子代理复核，确认入口、来源
标识、状态覆盖、主题一致性和基础可访问性；同时指出首屏看不到操作控件、
删除无二次确认、加载/失败/空态混淆、大视图与右侧栏选中不同步、画面加载
失败无反馈、停止/关机缺说明等问题。已据此把主画面限制为 16:9 且高度不超过
42vh/440px（全部操作和输入区在首屏内可见）、删除改为行内二次确认、加载
失败显示重试而非空态（头部/环境行显示 `!` 与错误提示）、选中状态提升到
会话共享 store、画面 `onError` 给出重试、按钮补充动作说明及 aria 状态。
随后再次在运行中的 DSH Desktop 用一台临时 mock VM 验证新布局、删除确认→
取消、右侧栏预览与后端说明，最后再次恢复原状态并清理测试数据。

### 后端扩展 ABI 与平台分层集成复测（2026-12-17）

另一会话完成并提交 `bc7ebf6 feat: add extensible backend ABI and session-scoped VM GUI`：

- 公开 ABI v1（`kernel/include/vmbridge/backend_plugin.h`、`vmb_backend_entry`
  → `describe_json`/`call_json`），CMake 产出 `vmbridge-backend-example.dll`
  并放到可执行文件旁的 `backends/`；内核在加载时校验 ABI、包装为普通
  `Backend`，`backend list/status` 标出 `origin: extension` 与扩展操作清单。
- CLI `backend operations` / `backend call` 与 MCP/插件工具
  `vm_backend_operations` / `vm_backend_call` 形成通用扩展入口，插件工具总数
  23；CMake 分为 `vmb_core_objects`、`vmb_platform_win` 与组合目标，动态库
  加载通过 `src/platform/platform.hpp`。
- 本轮集成：重新构建全部目标；`vmbridge_tests --no-version` **126/126、
  1200 assertions** 全通过；CLI smoke 通过；MCP 客户端 **23 工具**、扩展动态
  加载/操作调用/参数校验通过；`extension_smoke.ps1` 对构建产物与打包产物
  均通过（发现扩展、manifest、echo、创建/启动/状态/删除、坏 ABI 拒绝且不
  影响正常扩展）。
- 插件打包更新：将新 `vmbridge.exe`、i18n 与
  `backends/vmbridge-backend-example.dll` 同步至 `plugin/bin/`；`package.json`
  与 lock 升至 **0.4.0**，`files` 纳入 `bin/backends/*.dll`，`npm pack
  --dry-run` 确认 DLL 在包内；插件中英元数据补充原生扩展描述。
  宿主/Render/WebSocket **45/45** 通过（以 `plugin/bin/vmbridge.exe` 为
  kernel，工具目录与内核 MCP 23 工具对齐）。
- 热重载当前 DSH Desktop：`include:vm-bridge` 为 enabled / active，客户端
  会话视图/右侧状态/环境条目及页头按钮仍全部就位；实际打开左侧「虚拟机」
  的「后端」页，可见动态发现并标记为“已安装/可用”的
  **Example extension (example)**，与其余内置后端并列。真实内核状态保持
  原基线：全局后端 `vmware`、会话覆盖空、0 VM、0 audit。
