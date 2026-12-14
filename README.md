# dsh-vm-bridge

统一虚拟机管理组件：以 C++ Kernel（`vmbridge` CLI）为核心，把 Hyper-V、VMware Workstation Pro、Oracle VM VirtualBox、QEMU(+VNC)、Proxmox VE 与 Windows Sandbox 的虚拟机操作——创建/配置、电源与状态、内部画面、远程连接、鼠标键盘——统一为一套 API，并在其上提供 **MCP 交互通道**与 **DeepSeek Harness（DSH）插件交互通道**（AI 工具 + Web 界面：监视页、侧边栏、虚拟机列表与管理、后端设置、预设磁盘、授权、审计）。

> 状态：**设计阶段**。设计已登记于 [PLAN.md](PLAN.md)（需求映射、架构、后端能力矩阵、里程碑与验证），实施在用户确认后启动。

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

## 安装

（设计阶段：以下为规划步骤，随实施更新并验证）

- **DSH 插件**：DSH → **Plugins** → **Add plugin** 选择本仓库的 `plugin/` 目录（或 `plugin_manager install_bundle`）；安装后首次打开插件「后端设置」页完成后端选择向导（默认 Hyper-V）。
- **Kernel / CLI**：CMake 构建 `kernel/`（MSVC 或 MinGW-w64，C++20），产物 `vmbridge.exe` 可独立调用；`vmbridge mcp` 提供 stdio MCP 服务器，可接入任意 MCP 客户端。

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
| [design/icon-candidates/](design/icon-candidates/preview.svg) | 工具/插件图标候选 A–D（线条风格，待用户选定） |
| `kernel/` | C++20 Kernel 与 CLI（待实施） |
| `plugin/` | DSH 插件包 `@local/dsh-vm-bridge`（待实施） |
| [LICENSE](LICENSE) / [NOTICE](NOTICE) | GNU LGPL v3.0-only 官方正文 / 版权与免责声明 |

## 许可证

本仓库以 **GNU Lesser General Public License v3.0-only** 授权：`LICENSE` 为官方正文（逐字未改动），版权与免责声明见 `NOTICE`。
