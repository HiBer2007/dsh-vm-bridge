# dsh-vm-bridge

统一虚拟机管理组件：以 C++ Kernel（`vmbridge` CLI）为核心，把 Hyper-V、VMware Workstation Pro、Oracle VM VirtualBox、QEMU(+VNC)、Proxmox VE 与 Windows Sandbox 的虚拟机操作——创建/配置、电源与状态、内部画面、远程连接、鼠标键盘——统一为一套 API，并在其上提供 **MCP 交互通道**与 **DeepSeek Harness（DSH）插件交互通道**（AI 工具 + Web 界面：监视页、侧边栏、虚拟机列表与管理、后端设置、预设磁盘、授权、审计）。

> 状态：**M0–M7 已完成，M8 主体已落地，会话级 GUI 与后端选择已补齐**。7 个后端均提供真实实现，并补齐了 VM 快照、M8 Guest Agent（`vmbr-agent`）、Hyper-V WMI 原生画面/键鼠、VirtualBox 条件 VNC 扩展支持、QEMU over SSH 远程模式、PVE noVNC 票据与本地预设上传导入、插件后端设置向导、CLI delegate 回退与 WebSocket 实时画面流。已在本机实测：**VMware Workstation 17.6.4**、**VirtualBox 7.2.24**、**QEMU 11.1.4**（TUNA/ MSYS2）；**PVE** 用 fake HTTPS API + VNC-over-WebSocket 服务测试。Hyper-V 因本机 Windows 11 家庭版没有 `vmms` 服务，只完成实现与静态/纯函数测试。
>
> 最终验证（2026-12-17）：Kernel 单元测试 **126 cases / 1200 assertions** 全通过；CLI smoke、扩展冒烟（动态加载示例 DLL、调用自定义操作及 ABI 不兼容拒绝）与 **23 个工具**的 MCP 客户端端到端全通过；插件 Host/Render/WebSocket 测试 **45/45** 通过；真实 DSH Desktop 中用临时 mock VM 实测了顶部实时大画面、右侧状态/预览、环境监视条目、鼠标与文字输入、删除二次确认以及会话级后端覆盖，随后已完整恢复原内核状态。

## 特性（设计目标）

- 一套统一 API，三通道同构：CLI 直接调用 / MCP stdio / DSH 插件工具，参数与语义一致
- 会话级隔离：AI 默认只能看到并操作**本会话**创建的虚拟机；跨会话访问必须经用户明确授权（grant + 界面确认）
- 预设磁盘：只读 + 差分盘快速创建沙箱测试机；登记 `命名空间:名称` id、简述、详述，提供 8 项筛选查询
- 沙箱虚拟机：`disposition=sandbox` 必填最晚弃用时间 `expire_at`，到期自动销毁；另有常规（persistent）虚拟机
- 安装期选定后端（默认 Hyper-V）；可安装为**仅沙箱模式**（后端可用 Windows Sandbox）
- 远程主机后端：Hyper-V（WinRM）、QEMU+VNC（SSH）、PVE（HTTPS API）
- AI 每次操作必填 `purpose` 操作简述，显示于工具调用卡片并写入操作审计
- 诚实的能力矩阵：各后端截图/键鼠/远程连接能力显式建模，UI 如实呈现
- i18n：zh-CN / en-US 起步，可扩展
- 权限预检：操作前检查令牌级别；不足立即返回「权限不足」并交给 AI 抉择提权方式（Kernel UAC 自提权 / DSH 执行权限委托）
- Windows Sandbox 后端：生成 `.wsb`（网络/vGPU/内存、只读映射的共享目录与预设目录、登录脚本）；没有截图、键鼠、远程控制台 API，能力矩阵如实声明；`setup --backend windows-sandbox` 自动进入仅沙箱模式
- QEMU 后端：`qemu-img` 创建 qcow2 盘与 backing-file 差分盘，逐 VM 启动 `qemu-system-x86_64`，VNC 仅绑定回环，QMP 负责暂停/恢复/ACPI 关机，另有 `--extra whpx` 与 `--extra virtio` 可选
- VMware 后端：`vmrun`/`vmware-vdiskmanager` 管理 VMX 与磁盘，VMX 内嵌 VNC 绑定 `127.0.0.1`，截图/键鼠走共享 RFB 客户端；预设封盘为独立 VMDK 拷贝（不是 linked clone），子盘为完整 VMDK 拷贝
- VirtualBox 后端：`VBoxManage` 管理 VDI、差分介质与 VM；无 VNC 扩展时走 `controlvm screenshotpng` + WIC 与键盘输入，检测到 VNC 扩展包时自动切换到内置 VRDE VNC 并开放鼠标/远程控制台；能力位如实随扩展包存在状态变化
- PVE 后端：WinHTTP 调 HTTPS REST API（API Token 用 DPAPI 加密保存在 `credentials.dat`），创建/配置/启停/删除；画面与键鼠通过 PVE VNC WebSocket 复用 RFB 客户端；`connect info` 返回 vncproxy 票据、密码与 WebSocket URL（浏览器仍需 PVE 网页登录）；本地镜像预设会以 multipart `content=import` 上传到 `setup --import-storage <storage>`（默认 `local`，需启用 Import 内容类型），再用 `scsi0=...import-from=...` 导入为 VM 磁盘并清理临时卷；另支持 `--extra template=<vmid>` 与 `--extra import_from=<pve-volume>` 路径
- Hyper-V 后端：PowerShell 5.1 调用 Hyper-V 模块，支持本地或 PowerShell Remoting `--endpoint`；已实现 WMI v2 `GetVirtualSystemThumbnailImage` 截图及 `Msvm_Keyboard`/`Msvm_SyntheticMouse` 原生键鼠，远程模式使用远端 `C:\ProgramData\vmbridge` 路径并禁用本地预设
- **VM 快照**：`vm snapshot create/list/restore/delete <id>`；mock/QEMU/VMware/VirtualBox/PVE/Hyper-V 各自使用原生快照，Windows Sandbox 诚实地不支持
- **M8 Guest Agent**：`vmbr-agent.exe` 提供 guest 内桌面 PNG、完整键鼠、进程执行与文件上传/下载；`setup --guest-agent-token` 用 DPAPI 保存 token，VM 可通过 `--extra guest_agent=http://host:48231` 启用，`screen capture`/`input send` 自动优先使用；CLI 另有 `guest info|exec|upload|download`
- **QEMU over SSH**：`setup --backend qemu --endpoint user@host` 在 POSIX 远程主机运行 QEMU，使用本地 `ssh.exe` 双端口转发 VNC/QMP；远程模式不支持本地预设/ISO 上传
- **插件**：后端设置向导可切换后端并录入 PVE 凭据；监视页通过 WebSocket `/vm-bridge/screenshot/stream` 接收实时 PNG 帧，并借鉴 DSH CUA animations 的虚拟反馈指针（按 VM 预览显示、Session owner 持有/30 秒淡出；纯视觉提示，不是独立多指针输入）；包含 `plugin/docs/DETAIL.md`；Host 无条件注册「优先在沙箱与虚拟机中进行测试与调试任务」的强制系统提示词（不含关闭开关）
- **会话级虚拟机 GUI**：顶部会话视图新增「虚拟机」大画面视图（实时画面、启停/暂停/恢复/删除、直接鼠标点击与文字/按键输入）；右侧边栏可打开「虚拟机状态」标签（统计、实时预览、快捷操作）；对话区环境弹层新增虚拟机总数、运行中数量、当前会话后端三个监视条目，点击可打开右侧状态标签
- **会话级与逐操作后端选择**：每个会话可用 `vmbridge backend use <id>` / MCP 与插件 `vm_backend_use` 保存自己的默认后端（`--clear`/`clear` 恢复跟随全局）；创建 VM 可用 `--backend` 或 `vm_create.backend` 逐次覆盖。解析顺序为显式覆盖 → 会话默认 → 全局默认 → 内置默认；已有 VM 保留创建时的后端，Kernel、MCP 与 DSH 插件三条通道共用同一状态
- **可扩展后端 ABI**：公开 C 头文件 `kernel/include/vmbridge/backend_plugin.h` 定义 ABI v1（`vmb_backend_entry` → `describe_json` / `call_json`）；内核从 `<exe>/backends/` 或 `VMBRIDGE_BACKEND_DIR` 动态加载 DLL，包装成普通 `Backend`。参考扩展 `vmbridge-backend-example.dll` 提供 `example.echo` / `example.stats` 与完整创建/启动/状态/删除生命周期；`backend operations`、`backend call` 以及 MCP/插件工具 `vm_backend_operations` / `vm_backend_call` 是统一扩展入口。详见 [kernel/docs/ARCHITECTURE.md](kernel/docs/ARCHITECTURE.md)
- **平台分层**：CMake 拆为 `vmb_core_objects`（平台无关的领域、后端抽象、扩展宿主、工具表，不直接包含 Windows 头文件）与 `vmb_platform_win`（Windows 进程/HTTP/DPAPI/WIC、真实后端、CLI/MCP 服务端、共享库加载器），再由 `vmb_core` 组合。动态库加载只通过 `src/platform/platform.hpp`；POSIX 加载器已写好，其余 POSIX 平台层仍待补齐
- **CLI delegate**：`privilege elevate --mode delegate` 在独立 CLI 中按文档回退为单次 `uac-self` 并注明；DSH 插件的 delegate 路由仍走 harness shell

## 安装与构建

### Kernel / CLI

需要 CMake ≥ 3.24 与支持 C++20 的工具链（MSVC 2022 或 MinGW-w64）。以 VS 2022 生成器为例：

```powershell
cmake -S kernel -B kernel/build-vs -G "Visual Studio 17 2022" -A x64
cmake --build kernel/build-vs --config RelWithDebInfo
ctest --test-dir kernel/build-vs -C RelWithDebInfo --output-on-failure
```

产物 `vmbridge.exe` 可独立调用；`vmbridge mcp` 提供 stdio MCP 服务器，可接入任意 MCP 客户端。后端准备：

- **Windows Sandbox**：需要 Windows Pro / Enterprise / Education 并启用 `Containers-DisposableClientVM` 可选功能（Windows 11 家庭版不包含）；需要管理员令牌。`vmbridge setup --backend windows-sandbox` 会自动开启仅沙箱模式。
- **QEMU**：安装 `qemu-system-x86_64.exe` 与 `qemu-img.exe`（放在 PATH、`C:\Program Files\qemu` 或由 `VMBRIDGE_QEMU_DIR` 指定目录），然后 `vmbridge setup --backend qemu`。
- **VMware Workstation**：需已安装 `vmrun.exe` 与 `vmware-vdiskmanager.exe`；`vmbridge setup --backend vmware`。`vm create ... --extra guest_os=windows11-64` 可指定 VMware guestOS；`--extra vhv` 开启嵌套虚拟化。
- **VirtualBox**：需安装 `VBoxManage.exe`（`C:\Program Files\Oracle\VirtualBox` 或 `VMBRIDGE_VBOX_DIR`）；`vmbridge setup --backend virtualbox`。`--extra ostype=Windows11_64` 指定 guest 类型。
- **PVE**：`vmbridge setup --backend pve --endpoint https://<host>:8006 --token '<user>@<realm>!<tokenid>=<secret>' [--node <node>] [--storage local-lvm] [--bridge vmbr0] [--insecure]`；`--insecure` 用于自签证书（仅建议内网测试）。也可用环境变量 `VMBRIDGE_PVE_TOKEN` 临时提供 Token。
- **Hyper-V**：需 Windows 专业版/企业版/教育版并启用 Hyper-V 角色；远程用法为 `setup --backend hyperv --endpoint <host>`（PowerShell Remoting）。`--extra gen2`、`--extra switch=<name>`、`--extra guest_os=<name>`。
- 开发/CI 可使用 `mock` 后端；`vmbridge backend list` 会如实报告每个后端的可用性与原因。

### DSH 插件

DSH → **Plugins** → **Add plugin** 选择本仓库的 `plugin/` 目录（或 `plugin_manager install_bundle`）；安装后首次打开插件「后端设置」页完成后端选择向导（默认 Hyper-V）。插件通过环境中的 `vmbridge.exe` 调用 Kernel：默认查找 `plugin/bin/vmbridge.exe` 与 `kernel/build/vmbridge.exe`，也可在配置 `kernelPath` 中指定。

## 三种使用方式

| 方式 | 入口 | 说明 |
|---|---|---|
| CLI | `vmbridge <group> <verb>` | 全部能力，JSON 信封输出 |
| MCP | `vmbridge mcp` | 23 个 `vm_*` 工具，与 CLI 同一条实现 |
| DSH 插件 | 顶部「虚拟机」视图 + 左侧栏「虚拟机」管理面板 + 右侧状态标签 | 23 个工具 + 全屏实时画面与直接输入 + 管理界面（监视/列表/预设/后端/授权/审计）+ 受鉴权的画面与输入路由 |

插件面板的六个页签：**监视**（VM 卡片 + 画面 + 沙箱倒计时）、**虚拟机列表**（跨会话可见，含属主）、**预设磁盘**、**后端设置**（能力矩阵与所需权限）、**授权管理**、**操作审计**（含每次调用的 purpose）。

除了左侧栏的六个管理页签，当前会话的顶部视图还有「虚拟机」大画面；右侧边栏与对话区右上角的环境弹层提供状态、计数、预览和后端来源；会话级 GUI 只显示当前会话可见的 VM。

## 文件表

| 路径 | 说明 |
|---|---|
| [PLAN.md](PLAN.md) | 设计与实施计划：需求映射、架构、CLI/MCP/插件三通道、后端能力矩阵、里程碑与验证、风险 |
| [design/icon-candidates/](design/icon-candidates/preview.svg) | 工具/插件图标候选 A–D（线条风格；已选定 B 层叠窗口） |
| [kernel/](kernel/README.md) | C++20 Kernel、CLI、MCP、RFB 客户端/测试服务端与各后端实现 |
| [plugin/](plugin/index.js) | DSH 插件包 `@local/dsh-vm-bridge`：Host 工具/投影/路由 + Client 六页签面板 |
| [LICENSE](LICENSE) / [LICENSE.CN](LICENSE.CN) | OIHS 1.2 英文正式文本 / 中文译本 |

## 许可证

本项目采用 **OH IT'S HiBer'S SHIT 私有许可证（OIHS）版本 1.2**。OIHS 是私有、源码可用的许可证，不是开源许可证，不向公众授予使用许可。

除 OIHS 1.2 明确允许的情形外，任何使用均须取得单独的书面 OIHS-UAL；商业使用须取得明确允许商业使用的 UAL。官方发布的二进制发行文件可无需 UAL 用于非商业用途。贡献受 OIHS-CLA 管辖（参见 https://github.com/HiBer2007/OIHS）。

- 英文正式文本：[LICENSE](LICENSE)
- 中文译本：[LICENSE.CN](LICENSE.CN)

SPDX-License-Identifier: LicenseRef-OIHS-1.2
