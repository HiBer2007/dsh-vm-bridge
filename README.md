# dsh-vm-bridge

统一虚拟机管理组件：以 C++ Kernel（`vmbridge` CLI）为核心，把 Hyper-V、VMware Workstation Pro、Oracle VM VirtualBox、QEMU(+VNC)、Proxmox VE 与 Windows Sandbox 的虚拟机操作——创建/配置、电源与状态、内部画面、远程连接、鼠标键盘——统一为一套 API，并在其上提供 **MCP 交互通道**与 **DeepSeek Harness（DSH）插件交互通道**（AI 工具 + Web 界面：监视页、侧边栏、虚拟机列表与管理、后端设置、预设磁盘、授权、审计）。

> 状态：**M0–M6 已完成**，**M7 后端已全部落地**。7 个后端（mock、Hyper-V、VMware Workstation、VirtualBox、QEMU、Proxmox VE、Windows Sandbox）均提供真实实现，不再有探测桩。已在本机实测：**VMware Workstation 17.6.4**、**VirtualBox 7.2.24**（从清华 TUNA 镜像下载安装）、**QEMU 11.1.4**（从清华 TUNA 镜像经 MSYS2 安装）；**PVE** 用无依赖的 fake PVE HTTPS API + VNC-over-WebSocket 服务做了完整 REST/画面/键鼠测试。Hyper-V 因本机 Windows 11 家庭版没有 `vmms` 服务，只完成 PowerShell 后端实现与静态审查，未做真机验证。
>
> 最终验证（2026-12-16）：`ctest` **8/8 通过**（含真实 VMware / QEMU / VirtualBox smoke、PVE fake smoke），doctest **105 cases / 812 assertions** 全通过，插件 Host 测试 **7/7** 通过。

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
- VirtualBox 后端：`VBoxManage` 管理 VDI、差分介质与 VM；截图走 `controlvm screenshotpng` 并用 WIC 解码，键盘输入走 `keyboardputstring`/`keyboardputscancode`。该后端如实声明 `input: keyboard`：鼠标注入/远程控制台需要 VNC 扩展包或 Guest Additions，当前未提供
- PVE 后端：WinHTTP 调 HTTPS REST API（API Token 用 DPAPI 加密保存在 `credentials.dat`），创建/配置/启停/删除；画面与键鼠通过 PVE VNC WebSocket 复用 RFB 客户端；不支持本地镜像预设（`sandbox_disks:false`）
- Hyper-V 后端：PowerShell 5.1 调用 Hyper-V 模块，支持本地或 PowerShell Remoting `--endpoint`；能力声明 `screenshot:none`/`input:none`，远程控制台通过 `connect info` 返回 `vmconnect`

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
| MCP | `vmbridge mcp` | 20 个 `vm_*` 工具，与 CLI 同一条实现 |
| DSH 插件 | 左侧栏「虚拟机」面板 | 20 个工具 + 管理界面（监视/列表/预设/后端/授权/审计）+ 受鉴权的画面路由 |

插件面板的六个页签：**监视**（VM 卡片 + 画面 + 沙箱倒计时）、**虚拟机列表**（跨会话可见，含属主）、**预设磁盘**、**后端设置**（能力矩阵与所需权限）、**授权管理**、**操作审计**（含每次调用的 purpose）。

## 文件表

| 路径 | 说明 |
|---|---|
| [PLAN.md](PLAN.md) | 设计与实施计划：需求映射、架构、CLI/MCP/插件三通道、后端能力矩阵、里程碑与验证、风险 |
| [design/icon-candidates/](design/icon-candidates/preview.svg) | 工具/插件图标候选 A–D（线条风格；已选定 B 层叠窗口） |
| [kernel/](kernel/README.md) | C++20 Kernel、CLI、MCP、RFB 客户端/测试服务端与各后端实现 |
| [plugin/](plugin/index.js) | DSH 插件包 `@local/dsh-vm-bridge`：Host 工具/投影/路由 + Client 六页签面板 |
| [LICENSE](LICENSE) / [LICENSE.CN](LICENSE.CN) | OIHS 1.1 英文正式文本 / 中文译本 |

## 许可证

本项目采用 **OH IT'S HiBer'S SHIT 私有许可证（OIHS）版本 1.1**。OIHS 是私有、源码可用的许可证，不是开源许可证，不向公众授予使用许可。

除 OIHS 1.1 明确允许的情形外，任何使用均须取得单独的书面 OIHS-UAL；商业使用须取得明确允许商业使用的 UAL。官方发布的二进制发行文件可无需 UAL 用于非商业用途。贡献受 OIHS-CLA 管辖（参见 https://github.com/HiBer2007/OIHS）。

- 英文正式文本：[LICENSE](LICENSE)
- 中文译本：[LICENSE.CN](LICENSE.CN)

SPDX-License-Identifier: LicenseRef-OIHS-1.1
