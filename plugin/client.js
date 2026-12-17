// @local/dsh-vm-bridge — Client half.
//
// One left-sidebar entry ("Virtual machines") and the main panel it opens. The
// panel is read-mostly: it renders the Host route `/vm-bridge/state` (which is
// cookie-gated), posts UI actions to `/vm-bridge/action` and backend setup to
// `/vm-bridge/backend/setup`. Every VM operation still runs in the kernel; this
// half never talks to a hypervisor.
//
// Tabs: monitor, vm list, preset disks, backend, grants, audit.

window.__ModuleLoader__.load({
  id: '@local/dsh-vm-bridge',
  factory(require) {
    const React = require('react')
    const h = React.createElement
    const { useCallback, useEffect, useMemo, useRef, useState, useSyncExternalStore } = React

    const NS = 'vmBridge'
    const PANEL_ID = 'vm-bridge'
    const POLL_MS = 5000
    const TABS = ['monitor', 'list', 'presets', 'backend', 'grants', 'audit']
    const SESSION_VIEW_ID = 'vm-bridge'
    const RIGHT_TAB_KIND = 'vm-bridge.status'
    const RIGHT_TAB_ID = '@local/dsh-vm-bridge/status'
    const ENV_ROW_IDS = {
      machines: 'vm-bridge.env.machines',
      running: 'vm-bridge.env.running',
      backend: 'vm-bridge.env.backend',
    }

    // ---------------------------------------------------------------- i18n
    const zh = {
      'panel.title': '虚拟机',
      'panel.subtitle': '查看和管理虚拟机、预设磁盘与虚拟化后端',
      'tab.monitor': '概览',
      'tab.list': '虚拟机',
      'tab.presets': '预设磁盘',
      'tab.backend': '后端',
      'tab.grants': '跨会话共享',
      'tab.audit': '操作记录',
      'action.refresh': '刷新',
      'action.capture': '截图',
      'action.start': '启动',
      'action.stop': '停止',
      'action.shutdown': '关机',
      'action.delete': '删除',
      'state.off': '已关机',
      'state.running': '运行中',
      'state.paused': '已暂停',
      'state.saved': '已休眠',
      'state.unknown': '状态未知',
      'label.sandbox': '沙箱',
      'label.persistent': '持久',
      'label.remaining': '剩余时间',
      'label.remaining_inline': '剩余时间：',
      'label.expired': '已过期',
      'label.no_expiry': '长期保留',
      'label.owner': '所属会话',
      'label.backend': '后端',
      'label.token': '当前权限',
      'label.sandbox_only': '仅限沙箱',
      'label.yes': '是',
      'label.no': '否',
      'label.size': '大小',
      'label.refs': '正在使用',
      'label.scope': '范围',
      'label.grantee': '共享给',
      'label.until': '有效期至',
      'label.purpose': '用途',
      'label.operation': '操作',
      'label.session': '会话',
      'label.time': '时间',
      'label.capability': '此后端支持的功能',
      'label.required': '各操作所需权限',
      'label.id': 'ID',
      'label.name': '名称',
      'label.title': '标题',
      'label.tags': '标签',
      'label.vm': '虚拟机',
      'label.all_vms': '全部虚拟机',
      'label.available': '已安装',
      'label.implemented': '受支持',
      'label.modes': '模式',
      'label.reason': '说明',
      'label.active': '使用中',
      'label.capability_summary': '功能概览',
      'empty.vms': '还没有虚拟机。让助手创建一台，或在会话中调用 vm_create 工具即可开始。',
      'empty.presets': '还没有预设磁盘。登记一块只读系统镜像后，就能用它快速创建新的虚拟机。',
      'empty.grants': '暂时没有跨会话共享。虚拟机默认只有创建它的会话可以访问。',
      'empty.audit': '还没有操作记录。',
      'empty.monitor': '现在没有可查看的虚拟机。虚拟机运行后，这里会显示实时画面。',
      'note.screenshot_unavailable': '此后端暂不支持查看画面',
      'note.pointer_hint': '预览图上的光标标出助手最近一次点击、滚动或移动的位置，仅作提示。',
      'error.title': '加载失败',
      'loading': '正在加载…',
      'note.backend_hint': '选择要使用的虚拟化后端并填写连接信息，保存后立即生效。也可以在终端执行 vmbridge setup --backend <id> 完成同样的设置。',
      'note.grants_hint': '虚拟机默认只有创建它的会话可见。要共享给其他会话，需由属主会话执行 vmbridge auth grant，或在这里确认授权。',
      'setup.title': '后端设置',
      'setup.select': '选择后端',
      'setup.fields': '连接信息',
      'setup.endpoint': '服务器地址',
      'setup.placeholder_endpoint': 'https://pve.example:8006',
      'setup.placeholder_remote_endpoint': '主机名 或 https://主机:端口',
      'setup.token': 'API 令牌',
      'setup.placeholder_token': 'user@realm!tokenid=secret',
      'setup.token_hint': '输入框不会显示已保存的令牌。新令牌只会提交到本页的受保护接口，不会写入页面状态或日志，提交后立即清空。留空表示继续使用已保存的令牌。',
      'setup.node': '节点',
      'setup.placeholder_node': 'pve1',
      'setup.storage': '虚拟机存储',
      'setup.placeholder_storage': 'local-lvm',
      'setup.import_storage': '镜像导入存储',
      'setup.placeholder_import_storage': 'local',
      'setup.import_storage_hint': '上传本地预设镜像时使用的 PVE 存储，需要开启“导入（Import）”内容类型。留空使用默认值 local。',
      'setup.bridge': '网络桥',
      'setup.placeholder_bridge': 'vmbr0',
      'setup.insecure': '跳过证书校验（仅限可信内网）',
      'setup.optional': '选填；留空表示沿用当前设置或默认值',
      'setup.pve_note': 'Proxmox VE 需要填写服务器地址和 API 令牌；节点、存储、导入存储与网络桥都可以留空。',
      'setup.hyperv_note': 'Hyper-V 可连接远程主机；留空使用本机安装。',
      'setup.local_note': 'QEMU、VMware 与 VirtualBox 通常安装在本机；只有远程使用时才需要填写地址。',
      'setup.no_remote_note': '此后端无需连接信息，选中并保存即可切换。',
      'setup.save': '保存并切换',
      'setup.saving': '正在保存…',
      'setup.saved': '已保存，后端状态已刷新。',
      'setup.warnings': '来自虚拟化软件的提示',
      'setup.failed': '保存失败',
      'setup.need_backend': '请先选择一个后端',
      'cap.create': '创建',
      'cap.configure': '配置',
      'cap.snapshot': '快照',
      'cap.remote_connect': '远程控制台',
      'cap.screen': '画面',
      'cap.input': '键鼠',
      'cap.preset_clone': '预设磁盘',
      'view.tab': '虚拟机',
      'view.title': '虚拟机画面',
      'view.subtitle': '只看当前会话；查看实时画面，启停虚拟机，并直接点击或输入文字。',
      'view.machines': '本会话的虚拟机',
      'view.empty_title': '这个会话还没有虚拟机',
      'view.empty_hint': '先选择本会话使用的后端，再让助手创建一台虚拟机；运行后这里会显示实时画面。',
      'view.input_label': '发送文字到虚拟机',
      'view.input_placeholder': '输入 ASCII 文字，按回车发送',
      'view.input_send': '发送',
      'view.key_enter': '回车',
      'view.key_esc': 'Esc',
      'view.key_tab': 'Tab',
      'right.title': '虚拟机状态',
      'right.description': '查看当前会话的虚拟机状态与实时预览',
      'right.machines': '当前会话的虚拟机',
      'right.empty': '当前会话还没有虚拟机。',
      'right.total': '总计',
      'right.running': '运行中',
      'right.backend': '当前会话后端',
      'header.open': '当前会话的虚拟机',
      'env.machines': '虚拟机',
      'env.running': '运行中的虚拟机',
      'env.backend': '当前会话后端',
      'backend.name.hyperv': 'Hyper-V',
      'backend.name.vmware': 'VMware Workstation Pro',
      'backend.name.virtualbox': 'Oracle VM VirtualBox',
      'backend.name.qemu': 'QEMU（VNC）',
      'backend.name.pve': 'Proxmox VE',
      'backend.name.windows-sandbox': 'Windows 沙盒',
      'backend.name.mock': 'Mock（仅用于测试）',
      'backend.source.session': '仅本会话',
      'backend.source.global': '全局默认',
      'backend.source.default': '内置默认',
      'backend.source.override': '单次选择',
      'backend.follow_global': '跟随全局默认',
      'backend.this_session': '仅本会话',
      'backend.session_label': '当前会话后端',
      'action.pause': '暂停',
      'action.resume': '恢复',
      'action.cancel': '取消',
      'action.retry': '重试',
      'action.delete_confirm': '确认删除',
      'action.delete_hint': '删除会同时移除虚拟机磁盘，且无法撤销。',
      'action.pause_hint': '暂时挂起虚拟机，可随时恢复。',
      'action.stop_hint': '立即强制断电，不等待系统完成关机。',
      'action.shutdown_hint': '请求系统正常关机。',
      'screen.not_running': '虚拟机未运行。启动后这里会显示实时画面。',
      'screen.paused': '虚拟机已暂停。恢复后这里会继续显示实时画面。',
      'screen.keyboard_only': '此后端只支持键盘输入，不能点击画面。',
      'screen.input_unavailable': '此后端没有可用的键鼠输入。',
      'screen.live': '实时画面',
      'screen.image_error': '画面暂时获取失败。',
      'screen.click_hint': '点击画面发送左键；Shift+点击发送双击；Alt+点击发送中键；右键发送右键。',
      'right.backend_note': '会话后端用于新建虚拟机；已有虚拟机保留各自的创建后端。',
      'env.open_hint': '点击打开右侧虚拟机状态',
    }

    const en = {
      'panel.title': 'Virtual machines',
      'panel.subtitle': 'View and manage virtual machines, preset disks and virtualization backends',
      'tab.monitor': 'Overview',
      'tab.list': 'Machines',
      'tab.presets': 'Preset disks',
      'tab.backend': 'Backends',
      'tab.grants': 'Shared access',
      'tab.audit': 'Activity',
      'action.refresh': 'Refresh',
      'action.capture': 'Screenshot',
      'action.start': 'Start',
      'action.stop': 'Stop',
      'action.shutdown': 'Shut down',
      'action.delete': 'Delete',
      'state.off': 'Powered off',
      'state.running': 'Running',
      'state.paused': 'Paused',
      'state.saved': 'Hibernated',
      'state.unknown': 'Unknown',
      'label.sandbox': 'Sandbox',
      'label.persistent': 'Persistent',
      'label.remaining': 'Time left',
      'label.remaining_inline': 'Time left: ',
      'label.expired': 'Expired',
      'label.no_expiry': 'Stays until deleted',
      'label.owner': 'Owner session',
      'label.backend': 'Backend',
      'label.token': 'Access level',
      'label.sandbox_only': 'Sandbox only',
      'label.yes': 'yes',
      'label.no': 'no',
      'label.size': 'Size',
      'label.refs': 'In use',
      'label.scope': 'Scope',
      'label.grantee': 'Shared with',
      'label.until': 'Valid until',
      'label.purpose': 'Purpose',
      'label.operation': 'Operation',
      'label.session': 'Session',
      'label.time': 'Time',
      'label.capability': 'What this backend can do',
      'label.required': 'Access needed per task',
      'label.id': 'ID',
      'label.name': 'Name',
      'label.title': 'Title',
      'label.tags': 'Tags',
      'label.vm': 'Machine',
      'label.all_vms': 'All machines',
      'label.available': 'Installed',
      'label.implemented': 'Supported',
      'label.modes': 'Modes',
      'label.reason': 'Notes',
      'label.active': 'In use',
      'label.capability_summary': 'Capabilities',
      'empty.vms': 'No virtual machines yet. Ask your assistant to create one, or call the vm_create tool in a session.',
      'empty.presets': 'No preset disks yet. Register a read-only system image, then new machines can start from it in seconds.',
      'empty.grants': 'Nothing is shared with other sessions yet. Machines stay private to the session that created them.',
      'empty.audit': 'No activity yet.',
      'empty.monitor': 'Nothing to watch yet. When a machine is running, its live screen appears here.',
      'note.screenshot_unavailable': 'Live screen is not available for this backend',
      'note.pointer_hint': 'A cursor on a preview marks where the assistant last clicked, scrolled or moved. It is only a visual hint.',
      'error.title': 'Could not load the panel',
      'loading': 'Loading…',
      'note.backend_hint': 'Pick the backend to use and fill in its connection details; saving applies the change immediately. The same can be done from a terminal with vmbridge setup --backend <id>.',
      'note.grants_hint': 'Machines are private to the session that created them. To share one, its owner runs vmbridge auth grant, or approves the request here.',
      'setup.title': 'Backend settings',
      'setup.select': 'Choose a backend',
      'setup.fields': 'Connection details',
      'setup.endpoint': 'Server address',
      'setup.placeholder_endpoint': 'https://pve.example:8006',
      'setup.placeholder_remote_endpoint': 'host or https://host:port',
      'setup.token': 'API token',
      'setup.placeholder_token': 'user@realm!tokenid=secret',
      'setup.token_hint': 'The field never shows the stored token. A new token goes only to the protected route of this page, never into page state or logs, and the field is cleared right after saving. Leave it blank to keep the current token.',
      'setup.node': 'Node',
      'setup.placeholder_node': 'pve1',
      'setup.storage': 'Machine storage',
      'setup.placeholder_storage': 'local-lvm',
      'setup.import_storage': 'Image import storage',
      'setup.placeholder_import_storage': 'local',
      'setup.import_storage_hint': 'The PVE storage used when uploading local preset images. It must have the Import content type enabled. Leave blank for the default (local).',
      'setup.bridge': 'Network bridge',
      'setup.placeholder_bridge': 'vmbr0',
      'setup.insecure': 'Skip certificate verification (trusted networks only)',
      'setup.optional': 'Optional; leave blank to keep the current setting or the default',
      'setup.pve_note': 'Proxmox VE needs a server address and an API token; node, storage, import storage and bridge are optional.',
      'setup.hyperv_note': 'Hyper-V can connect to a remote host; leave blank to use the local installation.',
      'setup.local_note': 'QEMU, VMware and VirtualBox usually run on this computer; fill in an address only for a remote setup.',
      'setup.no_remote_note': 'This backend needs no connection details. Select it and save to switch.',
      'setup.save': 'Save and switch',
      'setup.saving': 'Saving…',
      'setup.saved': 'Saved. The backend state was refreshed.',
      'setup.warnings': 'Notes from the virtualization software',
      'setup.failed': 'Saving failed',
      'setup.need_backend': 'Choose a backend first',
      'cap.create': 'Create',
      'cap.configure': 'Configure',
      'cap.snapshot': 'Snapshots',
      'cap.remote_connect': 'Remote console',
      'cap.screen': 'Screen',
      'cap.input': 'Keyboard & mouse',
      'cap.preset_clone': 'Preset disks',
      'view.tab': 'Machines',
      'view.title': 'Machine screen',
      'view.subtitle': 'This session only: watch the live screen, control machines, and click or type directly.',
      'view.machines': 'Machines in this session',
      'view.empty_title': 'No machines in this session yet',
      'view.empty_hint': 'Pick a backend for this session, then ask your assistant to create a machine. Its live screen appears here once it runs.',
      'view.input_label': 'Send text to the machine',
      'view.input_placeholder': 'Type ASCII text and press Enter',
      'view.input_send': 'Send',
      'view.key_enter': 'Enter',
      'view.key_esc': 'Esc',
      'view.key_tab': 'Tab',
      'right.title': 'VM status',
      'right.description': 'See this session’s machine status and live preview',
      'right.machines': 'Machines in this session',
      'right.empty': 'No machines in this session yet.',
      'right.total': 'Total',
      'right.running': 'Running',
      'right.backend': 'Session backend',
      'header.open': 'Machines in this session',
      'env.machines': 'Machines',
      'env.running': 'Running now',
      'env.backend': 'Session backend',
      'backend.name.hyperv': 'Hyper-V',
      'backend.name.vmware': 'VMware Workstation Pro',
      'backend.name.virtualbox': 'Oracle VM VirtualBox',
      'backend.name.qemu': 'QEMU (VNC)',
      'backend.name.pve': 'Proxmox VE',
      'backend.name.windows-sandbox': 'Windows Sandbox',
      'backend.name.mock': 'Mock (for testing)',
      'backend.source.session': 'This session',
      'backend.source.global': 'Global default',
      'backend.source.default': 'Built-in default',
      'backend.source.override': 'One-off choice',
      'backend.follow_global': 'Use global default',
      'backend.this_session': 'This session only',
      'backend.session_label': 'Session backend',
      'action.pause': 'Pause',
      'action.resume': 'Resume',
      'action.cancel': 'Cancel',
      'action.retry': 'Retry',
      'action.delete_confirm': 'Confirm delete',
      'action.delete_hint': 'Deleting also removes the VM disks and cannot be undone.',
      'action.pause_hint': 'Temporarily suspend the machine; resume it later.',
      'action.stop_hint': 'Cut power immediately without waiting for the guest to shut down.',
      'action.shutdown_hint': 'Ask the guest operating system to shut down cleanly.',
      'screen.not_running': 'This machine is not running. Start it to see the live screen here.',
      'screen.paused': 'This machine is paused. Resume it to continue seeing the live screen here.',
      'screen.keyboard_only': 'This backend accepts keyboard input only; clicking the screen is disabled.',
      'screen.input_unavailable': 'This backend has no keyboard or pointer input.',
      'screen.live': 'Live',
      'screen.image_error': 'The screen could not be fetched right now.',
      'screen.click_hint': 'Click the screen for a left click; Shift+click for a double click; Alt+click for a middle click; right-click for a right click.',
      'right.backend_note': 'The session backend is used for new machines; each existing machine keeps the backend that created it.',
      'env.open_hint': 'Open the VM status sidebar',
    }

    // ------------------------------------------------------------- artwork
    // The chosen "layered windows" mark: a display with two stacked windows.
    // Strokes use currentColor so the icon follows the host theme.
    function VmMark({ size = 16 }) {
      return h(
        'svg',
        {
          viewBox: '0 0 36 36',
          width: size,
          height: size,
          fill: 'none',
          'aria-hidden': true,
          style: { display: 'block' },
        },
        h('g', {
          stroke: 'currentColor',
          strokeWidth: 2,
          strokeLinecap: 'round',
          strokeLinejoin: 'round',
        },
          h('rect', { x: 6, y: 6.6, width: 24, height: 16.4, rx: 2.5 }),
          h('path', { d: 'M18 23v4' }),
          h('path', { d: 'M13 27h10' }),
          h('rect', { x: 11.4, y: 9.6, width: 8.8, height: 6.6, rx: 1.2 }),
          h('rect', { x: 15.8, y: 12.2, width: 8.8, height: 6.6, rx: 1.2 }),
        ),
      )
    }

    const STYLE_ID = 'dsvmb-styles'
    const STYLES = `
.dsvmb_panel{display:flex;flex-direction:column;min-height:0;height:100%;color:var(--dsw-alias-label-primary)}
.dsvmb_head{display:flex;align-items:flex-start;gap:12px;padding:20px 24px 12px;border-bottom:1px solid var(--dsw-alias-border-l1)}
.dsvmb_title{margin:0;font-size:16px;line-height:24px;font-weight:600}
.dsvmb_sub{margin:2px 0 0;font-size:12px;line-height:18px;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary))}
.dsvmb_headActions{margin-left:auto;display:flex;gap:8px}
.dsvmb_tabs{display:flex;gap:2px;padding:8px 20px 0;border-bottom:1px solid var(--dsw-alias-border-l1);overflow-x:auto}
.dsvmb_tab{appearance:none;border:0;background:0 0;padding:8px 10px;border-radius:8px 8px 0 0;font:inherit;font-size:12px;line-height:18px;color:var(--dsw-alias-label-secondary);cursor:pointer;white-space:nowrap}
.dsvmb_tab[aria-selected=true]{color:var(--dsw-alias-label-primary);background:var(--dsw-alias-bg-layer-2);box-shadow:inset 0 -2px 0 var(--dsw-alias-brand-primary)}
.dsvmb_tab:hover{color:var(--dsw-alias-label-primary)}
.dsvmb_tab:focus-visible{outline:2px solid var(--dsw-alias-brand-primary);outline-offset:-2px}
.dsvmb_body{flex:1;min-height:0;overflow:auto;padding:16px 24px 28px}
.dsvmb_grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(260px,1fr));gap:12px}
.dsvmb_card{border:1px solid var(--dsw-alias-border-l1);border-radius:12px;background:var(--dsw-alias-bg-layer-1);overflow:hidden;display:flex;flex-direction:column}
.dsvmb_thumb{position:relative;aspect-ratio:4/3;background:var(--dsw-alias-bg-layer-2);display:flex;align-items:center;justify-content:center;overflow:hidden}
.dsvmb_thumb img{width:100%;height:100%;object-fit:contain;display:block}
.dsvmb_pointer{position:absolute;z-index:2;width:0;height:0;pointer-events:none;transform:translate(-2px,-2px);opacity:.92}
.dsvmb_pointerIcon{position:absolute;left:-2px;top:-2px;width:21px;height:21px;filter:drop-shadow(0 1px 2px rgba(0,0,0,.5));animation:dsvmb_ptr_in .18s ease-out}
.dsvmb_pointerRing{position:absolute;left:-13px;top:-13px;width:24px;height:24px;border-radius:50%;border:2px solid var(--dsw-alias-brand-primary,#3488ff);opacity:0;pointer-events:none}
.dsvmb_pointer[data-gesture=click] .dsvmb_pointerRing,.dsvmb_pointer[data-gesture=wheel] .dsvmb_pointerRing{animation:dsvmb_ptr_ring .35s ease-out}
.dsvmb_pointer[data-gesture=wheel] .dsvmb_pointerRing{border-style:dashed}
@keyframes dsvmb_ptr_in{from{opacity:0;transform:scale(.8)}to{opacity:1;transform:scale(1)}}
@keyframes dsvmb_ptr_ring{0%{opacity:.85;transform:scale(.35)}100%{opacity:0;transform:scale(1.1)}}
@media (prefers-reduced-motion:reduce){.dsvmb_pointerIcon,.dsvmb_pointerRing{animation:none}}
.dsvmb_thumbEmpty{color:var(--dsw-alias-label-tertiary);font-size:11px;padding:8px;text-align:center}
.dsvmb_cardBody{padding:10px 12px;display:flex;flex-direction:column;gap:6px;min-height:0}
.dsvmb_name{font-size:13px;line-height:18px;font-weight:500;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.dsvmb_meta{display:flex;flex-wrap:wrap;gap:6px;align-items:center;font-size:11px;line-height:16px;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary))}
.dsvmb_num{display:inline-block;min-width:6ch;text-align:right;font-variant-numeric:tabular-nums}
.dsvmb_dot{width:7px;height:7px;border-radius:50%;display:inline-block;background:var(--dsw-alias-label-tertiary)}
.dsvmb_dot[data-state=running]{background:var(--dsw-alias-state-ok-primary,var(--dsw-alias-brand-primary))}
.dsvmb_dot[data-state=off]{background:var(--dsw-alias-label-tertiary)}
.dsvmb_dot[data-state=paused]{background:var(--dsw-alias-state-warn-primary,var(--dsw-alias-brand-primary))}
.dsvmb_badge{display:inline-flex;align-items:center;gap:4px;padding:1px 6px;border-radius:999px;border:1px solid var(--dsw-alias-border-l1);font-size:10px;line-height:14px}
.dsvmb_badge[data-kind=sandbox]{color:var(--dsw-alias-state-warn-primary,var(--dsw-alias-brand-primary))}
.dsvmb_rowActions{display:flex;gap:6px;flex-wrap:wrap;margin-top:2px}
.dsvmb_btn{appearance:none;border:1px solid var(--dsw-alias-border-l1);background:0 0;color:var(--dsw-alias-label-primary);border-radius:8px;padding:3px 9px;font:inherit;font-size:11px;line-height:16px;cursor:pointer}
.dsvmb_btn:hover{background:var(--dsw-alias-interactive-bg-hover,var(--dsw-alias-bg-layer-2))}
.dsvmb_btn:focus-visible{outline:2px solid var(--dsw-alias-brand-primary);outline-offset:1px}
.dsvmb_btn[disabled]{opacity:.5;cursor:default}
.dsvmb_btn[data-tone=danger]{color:var(--dsw-alias-state-error-primary,var(--dsw-alias-label-primary))}
.dsvmb_table{width:100%;border-collapse:collapse;font-size:12px}
.dsvmb_table th{text-align:left;font-weight:500;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary));padding:6px 8px;border-bottom:1px solid var(--dsw-alias-border-l1);white-space:nowrap}
.dsvmb_table td{padding:6px 8px;border-bottom:1px solid var(--dsw-alias-border-l1);vertical-align:top}
.dsvmb_mono{font-family:ui-monospace,SFMono-Regular,Consolas,monospace;font-size:11px}
.dsvmb_empty{padding:40px 12px;text-align:center;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary));font-size:12px;line-height:18px}
.dsvmb_error{margin:0 0 12px;padding:10px 12px;border-radius:10px;border:1px solid var(--dsw-alias-state-error-primary,var(--dsw-alias-border-l1));color:var(--dsw-alias-state-error-primary,var(--dsw-alias-label-primary));font-size:12px;line-height:18px;overflow-wrap:anywhere}
.dsvmb_note{font-size:11px;line-height:17px;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary));margin:10px 0 0}
.dsvmb_kv{display:grid;grid-template-columns:max-content 1fr;gap:6px 16px;font-size:12px;line-height:18px;margin:0 0 14px}
.dsvmb_kv dt{color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary))}
.dsvmb_kv dd{margin:0;overflow-wrap:anywhere}
.dsvmb_caps{display:flex;flex-wrap:wrap;gap:6px}
.dsvmb_sectionTitle{margin:18px 0 8px;font-size:12px;font-weight:600;color:var(--dsw-alias-label-secondary)}
.dsvmb_wizard{margin:14px 0 0;padding:12px 14px;border:1px solid var(--dsw-alias-border-l1);border-radius:12px;background:var(--dsw-alias-bg-layer-1)}
.dsvmb_backendList{display:grid;gap:8px}
.dsvmb_backendOption{display:flex;gap:10px;align-items:flex-start;padding:9px 10px;border:1px solid var(--dsw-alias-border-l1);border-radius:10px;background:var(--dsw-alias-bg-layer-2);cursor:pointer}
.dsvmb_backendOption[data-selected=true]{border-color:var(--dsw-alias-brand-primary);box-shadow:inset 0 0 0 1px var(--dsw-alias-brand-primary)}
.dsvmb_backendOption input{margin:3px 0 0}
.dsvmb_backendInfo{display:flex;flex-direction:column;gap:4px;min-width:0;flex:1}
.dsvmb_backendLine{display:flex;flex-wrap:wrap;align-items:center;gap:6px;font-size:12px;line-height:18px}
.dsvmb_backendReason{font-size:11px;line-height:17px;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary));overflow-wrap:anywhere}
.dsvmb_form{display:grid;gap:10px;margin-top:10px}
.dsvmb_field{display:flex;flex-direction:column;gap:4px;font-size:12px;line-height:18px}
.dsvmb_field label{font-weight:500}
.dsvmb_field input[type=text],.dsvmb_field input[type=password],.dsvmb_field input:not([type]){appearance:none;border:1px solid var(--dsw-alias-border-l1);border-radius:8px;background:var(--dsw-alias-bg-layer-2);color:var(--dsw-alias-label-primary);padding:6px 8px;font:inherit;font-size:12px;line-height:18px;min-width:0}
.dsvmb_field input:focus-visible{outline:2px solid var(--dsw-alias-brand-primary);outline-offset:1px}
.dsvmb_check{display:flex;align-items:center;gap:8px;font-size:12px;line-height:18px}
.dsvmb_check input{margin:0}
.dsvmb_hint{font-size:11px;line-height:17px;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary));overflow-wrap:anywhere}
.dsvmb_success{margin:0 0 12px;padding:10px 12px;border-radius:10px;border:1px solid var(--dsw-alias-border-l1);background:var(--dsw-alias-bg-layer-2);font-size:12px;line-height:18px;overflow-wrap:anywhere}
.dsvmb_success ul{margin:6px 0 0;padding-left:18px}
.dsvmb_wizardActions{display:flex;gap:8px;align-items:center;margin-top:12px}
.dsvmb_warn{margin:0;padding:9px 12px;border:1px solid var(--dsw-alias-border-l1);border-radius:10px;background:var(--dsw-alias-bg-layer-1);color:var(--dsw-alias-label-secondary);font-size:11px;line-height:17px;overflow-wrap:anywhere}
.dsvmb_svRoot{display:flex;flex-direction:column;gap:14px;min-height:0;height:100%;box-sizing:border-box;padding:18px 24px 28px;overflow:auto;color:var(--dsw-alias-label-primary)}
.dsvmb_svRoot *,.dsvmb_side *{box-sizing:border-box}
.dsvmb_svHead{display:flex;align-items:flex-start;justify-content:space-between;gap:16px;flex-wrap:wrap}
.dsvmb_svHeading{display:flex;align-items:flex-start;gap:10px;min-width:0}
.dsvmb_svMark{display:inline-flex;align-items:center;justify-content:center;width:36px;height:36px;border-radius:10px;border:1px solid var(--dsw-alias-border-l1);background:var(--dsw-alias-bg-layer-2);color:var(--dsw-alias-label-secondary);flex:none}
.dsvmb_svTitle{margin:0;font-size:18px;line-height:26px;font-weight:600}
.dsvmb_svSub{margin:4px 0 0;font-size:12px;line-height:18px;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary));max-width:680px}
.dsvmb_svHeadMeta{display:flex;align-items:center;justify-content:flex-end;gap:8px;flex-wrap:wrap}
.dsvmb_svBackend{display:flex;align-items:center;gap:6px;font-size:11px;color:var(--dsw-alias-label-secondary);white-space:nowrap}
.dsvmb_select{appearance:auto;border:1px solid var(--dsw-alias-border-l1);border-radius:8px;background:var(--dsw-alias-bg-layer-2);color:var(--dsw-alias-label-primary);padding:4px 8px;font:inherit;font-size:12px;line-height:18px;max-width:220px}
.dsvmb_select:focus-visible{outline:2px solid var(--dsw-alias-brand-primary);outline-offset:1px}
.dsvmb_srcBadge{display:inline-flex;align-items:center;padding:1px 7px;border-radius:999px;border:1px solid var(--dsw-alias-border-l1);font-size:10px;line-height:16px;color:var(--dsw-alias-label-secondary);white-space:nowrap}
.dsvmb_svBody{display:flex;align-items:flex-start;gap:16px;min-height:0}
.dsvmb_svRail{width:236px;flex:none;display:flex;flex-direction:column;gap:6px;min-width:0}
.dsvmb_svRailHead{display:flex;align-items:center;justify-content:space-between;gap:8px;padding:2px 4px 4px;font-size:11px;line-height:16px;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary))}
.dsvmb_svCount{padding:0 6px;border:1px solid var(--dsw-alias-border-l1);border-radius:999px;font-size:10px;line-height:16px}
.dsvmb_svItem{appearance:none;display:flex;align-items:center;gap:8px;width:100%;text-align:left;padding:8px 10px;border:1px solid transparent;border-radius:10px;background:transparent;color:inherit;cursor:pointer;font:inherit}
.dsvmb_svItem:hover{background:var(--dsw-alias-bg-layer-2)}
.dsvmb_svItem[data-selected=true]{border-color:var(--dsw-alias-border-l1);background:var(--dsw-alias-bg-layer-2)}
.dsvmb_svItem:focus-visible{outline:2px solid var(--dsw-alias-brand-primary);outline-offset:-1px}
.dsvmb_svItemBody{display:flex;flex-direction:column;gap:2px;min-width:0;flex:1}
.dsvmb_svItemName{font-size:12px;line-height:18px;font-weight:500;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.dsvmb_svItemMeta{font-size:10px;line-height:15px;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary));overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.dsvmb_svStage{flex:1;min-width:0;display:flex;flex-direction:column;gap:12px}
.dsvmb_svStageHead{display:flex;align-items:flex-start;justify-content:space-between;gap:12px;flex-wrap:wrap}
.dsvmb_svName{font-size:16px;line-height:24px;font-weight:600;overflow-wrap:anywhere}
.dsvmb_svMeta{display:flex;flex-wrap:wrap;align-items:center;gap:6px;font-size:11px;line-height:16px;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary))}
.dsvmb_svId{width:100%;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary));overflow-wrap:anywhere}
.dsvmb_svCountdown{white-space:nowrap}
.dsvmb_screen{position:relative;width:min(100%,calc(min(42vh,440px) * 1.7778));aspect-ratio:16/9;align-self:center;border:1px solid var(--dsw-alias-border-l1);border-radius:14px;background:var(--dsw-alias-bg-layer-2);overflow:hidden;display:flex;align-items:center;justify-content:center}
.dsvmb_screen img{display:block;width:100%;height:100%;object-fit:contain;user-select:none}
.dsvmb_screenInteractive img{cursor:crosshair}
.dsvmb_screenEmpty{padding:24px;text-align:center;font-size:12px;line-height:19px;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary));display:flex;flex-direction:column;align-items:center;gap:8px}
.dsvmb_screenLive{position:absolute;left:10px;top:10px;display:inline-flex;align-items:center;gap:5px;padding:2px 8px;border-radius:999px;background:var(--dsw-alias-bg-layer-1);border:1px solid var(--dsw-alias-border-l1);font-size:10px;line-height:16px;color:var(--dsw-alias-label-secondary);pointer-events:none}
.dsvmb_screenLive::before{content:'';width:6px;height:6px;border-radius:50%;background:var(--dsw-alias-state-ok-primary,var(--dsw-alias-brand-primary))}
.dsvmb_svControls{display:flex;align-items:center;gap:8px;flex-wrap:wrap}
.dsvmb_btnBig{min-height:32px;padding:6px 12px;font-size:12px;line-height:18px;border-radius:9px}
.dsvmb_svControls .dsvmb_btn,.dsvmb_svInputForm .dsvmb_btn,.dsvmb_svKeys .dsvmb_btn,.dsvmb_rowActions .dsvmb_btn{min-height:30px}
.dsvmb_svHint{font-size:11px;line-height:17px;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary))}
.dsvmb_svInputRow{display:flex;flex-direction:column;gap:6px;padding:10px 12px;border:1px solid var(--dsw-alias-border-l1);border-radius:12px;background:var(--dsw-alias-bg-layer-1)}
.dsvmb_svInputLabel{font-size:11px;line-height:16px;color:var(--dsw-alias-label-secondary);font-weight:500}
.dsvmb_svInputForm{display:flex;align-items:center;gap:8px}
.dsvmb_svInput{appearance:none;flex:1;min-width:0;border:1px solid var(--dsw-alias-border-l1);border-radius:8px;background:var(--dsw-alias-bg-layer-2);color:var(--dsw-alias-label-primary);padding:6px 8px;font:inherit;font-size:12px;line-height:18px}
.dsvmb_svInput:focus-visible{outline:2px solid var(--dsw-alias-brand-primary);outline-offset:1px}
.dsvmb_svKeys{display:flex;gap:6px;flex-wrap:wrap}
.dsvmb_svEmpty{display:flex;flex-direction:column;align-items:center;gap:8px;text-align:center;padding:60px 24px;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary))}
.dsvmb_svEmptyMark{display:inline-flex;align-items:center;justify-content:center;width:64px;height:64px;border:1px solid var(--dsw-alias-border-l1);border-radius:18px;background:var(--dsw-alias-bg-layer-1);color:var(--dsw-alias-label-secondary)}
.dsvmb_svEmptyTitle{margin:4px 0 0;font-size:15px;line-height:22px;color:var(--dsw-alias-label-primary);font-weight:600}
.dsvmb_svEmptyHint{margin:0;max-width:440px;font-size:12px;line-height:19px;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary))}
.dsvmb_side{display:flex;flex-direction:column;gap:12px;min-height:0;height:100%;overflow:auto;box-sizing:border-box;padding:14px;color:var(--dsw-alias-label-primary)}
.dsvmb_sideHead{display:flex;align-items:center;justify-content:space-between;gap:8px}
.dsvmb_sideHeading{display:flex;align-items:center;gap:9px;min-width:0}
.dsvmb_sideTitle{margin:0;font-size:15px;line-height:22px;font-weight:600}
.dsvmb_sideField{display:flex;flex-direction:column;gap:6px;padding:10px 12px;border:1px solid var(--dsw-alias-border-l1);border-radius:12px;background:var(--dsw-alias-bg-layer-1)}
.dsvmb_sideLabel{font-size:11px;line-height:16px;font-weight:500;color:var(--dsw-alias-label-secondary)}
.dsvmb_sideBackendRow{display:flex;align-items:center;gap:8px;flex-wrap:wrap}
.dsvmb_sideStats{display:grid;grid-template-columns:1fr 1fr;gap:8px}
.dsvmb_stat{display:flex;flex-direction:column;gap:1px;padding:9px 12px;border:1px solid var(--dsw-alias-border-l1);border-radius:12px;background:var(--dsw-alias-bg-layer-1)}
.dsvmb_statValue{font-size:20px;line-height:26px;font-weight:600;font-variant-numeric:tabular-nums}
.dsvmb_statLabel{font-size:11px;line-height:16px;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary))}
.dsvmb_sideEmpty{padding:22px 8px;text-align:center;font-size:12px;line-height:19px;color:var(--dsw-alias-label-tertiary,var(--dsw-alias-label-secondary))}
.dsvmb_sideVmList{display:flex;flex-wrap:wrap;gap:6px}
.dsvmb_sideVm{appearance:none;display:inline-flex;align-items:center;gap:6px;max-width:100%;border:1px solid var(--dsw-alias-border-l1);border-radius:999px;background:transparent;color:var(--dsw-alias-label-secondary);padding:4px 9px;font:inherit;font-size:11px;line-height:16px;cursor:pointer}
.dsvmb_sideVm:hover{background:var(--dsw-alias-bg-layer-2)}
.dsvmb_sideVm[data-selected=true]{border-color:var(--dsw-alias-brand-primary);color:var(--dsw-alias-label-primary)}
.dsvmb_sideVmName{min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.dsvmb_sidePreview{display:flex;flex-direction:column;gap:8px;padding:10px;border:1px solid var(--dsw-alias-border-l1);border-radius:14px;background:var(--dsw-alias-bg-layer-1)}
.dsvmb_sidePreviewHead{display:flex;align-items:center;justify-content:space-between;gap:8px;min-width:0}
.dsvmb_sideVmTitle{min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;font-size:13px;line-height:18px;font-weight:600}
.dsvmb_hdrBtn{display:inline-flex;align-items:center;gap:4px;height:24px;padding:0 8px;border-radius:999px;border:1px solid var(--dsw-alias-border-l2);background-color:transparent;color:var(--dsw-alias-label-secondary);font:inherit;font-size:12px;line-height:1;cursor:pointer;transition:background-color .15s ease,color .15s ease}
.dsvmb_hdrBtn:hover{background-color:var(--dsw-alias-bg-layer-2);color:var(--dsw-alias-label-primary)}
.dsvmb_hdrBtn:focus-visible{outline:2px solid var(--dsw-alias-brand-primary);outline-offset:1px}
.dsvmb_hdrBtn[data-active=true]{color:var(--dsw-alias-label-primary);border-color:var(--dsw-alias-brand-primary)}
.dsvmb_hdrIcon{display:grid;place-items:center}
.dsvmb_hdrBadge{font-variant-numeric:tabular-nums;font-size:11px;font-weight:600}
.dsvmb_envValue{font-size:11px;font-variant-numeric:tabular-nums;color:var(--dsw-alias-label-secondary);max-width:140px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.dsvmb_envValue[data-error=true]{color:var(--dsw-alias-state-error-primary,var(--dsw-alias-label-primary));font-weight:600}
@media (max-width:780px){.dsvmb_svBody{flex-direction:column}.dsvmb_svRail{width:100%;flex-direction:row;flex-wrap:wrap}.dsvmb_svRailHead{width:100%}.dsvmb_svItem{width:auto;max-width:100%}}
@media (prefers-reduced-motion:reduce){.dsvmb_tab,.dsvmb_hdrBtn{transition:none}}
`

    function installStyles(ctx) {
      if (typeof document === 'undefined') return
      ctx.effect(() => {
        if (document.getElementById(STYLE_ID)) return () => {}
        const element = document.createElement('style')
        element.id = STYLE_ID
        element.textContent = STYLES
        document.head.appendChild(element)
        return () => element.remove()
      }, 'vm-bridge: styles')
    }

    // ------------------------------------------------------------ data layer
    async function readState(session, compact = false) {
      const url = `/vm-bridge/state?session=${encodeURIComponent(session)}${compact ? '&compact=1' : ''}`
      const response = await fetch(url, { credentials: 'same-origin', headers: { accept: 'application/json' } })
      const body = await response.json().catch(() => undefined)
      if (body === undefined) throw new Error(`state route returned ${response.status}`)
      if (body.ok !== true) throw new Error(body.error?.message ?? body.error?.code ?? 'state failed')
      return body.data
    }

    async function postAction(payload) {
      const response = await fetch('/vm-bridge/action', {
        method: 'POST',
        credentials: 'same-origin',
        headers: { 'content-type': 'application/json' },
        body: JSON.stringify(payload),
      })
      const body = await response.json().catch(() => undefined)
      if (body === undefined) throw new Error(`action route returned ${response.status}`)
      if (body.ok !== true) throw new Error(body.error?.message ?? body.error?.code ?? 'action failed')
      return body.data
    }

    async function postBackendSetup(payload) {
      const response = await fetch('/vm-bridge/backend/setup', {
        method: 'POST',
        credentials: 'same-origin',
        headers: { 'content-type': 'application/json' },
        body: JSON.stringify(payload),
      })
      const body = await response.json().catch(() => undefined)
      if (body === undefined) throw new Error(`backend setup route returned ${response.status}`)
      if (body.ok !== true) {
        const code = typeof body.error?.code === 'string' ? body.error.code : ''
        const message = typeof body.error?.message === 'string' ? body.error.message : ''
        const detail = [code, message].filter(part => part !== '').join(': ')
        const failure = new Error(detail || `backend setup failed (${response.status})`)
        failure.code = code
        failure.status = response.status
        throw failure
      }
      return body.data
    }

    async function postBackendUse(payload) {
      const response = await fetch('/vm-bridge/backend/use', {
        method: 'POST',
        credentials: 'same-origin',
        headers: { 'content-type': 'application/json' },
        body: JSON.stringify(payload),
      })
      const body = await response.json().catch(() => undefined)
      if (body === undefined) throw new Error(`backend selection route returned ${response.status}`)
      if (body.ok !== true) {
        throw new Error(body.error?.message ?? body.error?.code ?? 'backend selection failed')
      }
      return body.data
    }

    function screenshotUrl(vm, nonce) {
      const owner = encodeURIComponent(vm.owner_session ?? '')
      return `/vm-bridge/screenshot?vm=${encodeURIComponent(vm.id)}&session=${owner}&t=${nonce}`
    }

    function screenshotStreamUrl(vm) {
      const owner = encodeURIComponent(vm.owner_session ?? '')
      const secure = typeof window !== 'undefined' && window.location?.protocol === 'https:'
      const host = typeof window !== 'undefined' && window.location ? window.location.host : ''
      return `${secure ? 'wss' : 'ws'}://${host}/vm-bridge/screenshot/stream`
        + `?vm=${encodeURIComponent(vm.id)}&session=${owner}`
    }

    // Pushes live PNG frames while the VM is running. Until the first frame (or
    // when WebSocket is unavailable) the component falls back to the existing
    // authenticated single-image route.
    function useScreenshotStream(vm, enabled, onPointer) {
      const [frameUrl, setFrameUrl] = useState(null)
      useEffect(() => {
        setFrameUrl(null)
        if (!enabled) return undefined
        if (typeof window === 'undefined' || typeof WebSocket === 'undefined'
            || typeof URL === 'undefined' || typeof URL.createObjectURL !== 'function') {
          return undefined
        }
        let stopped = false
        let socket
        let retryTimer
        let objectUrl = null
        let failures = 0
        let fatal = false
        const clearObjectUrl = () => {
          if (objectUrl !== null) {
            try { URL.revokeObjectURL(objectUrl) } catch { /* already revoked */ }
            objectUrl = null
          }
        }
        const reconnect = () => {
          if (stopped || fatal) return
          failures = Math.min(failures + 1, 6)
          retryTimer = window.setTimeout(connect, Math.min(5000, 500 * failures))
        }
        const connect = () => {
          if (stopped) return
          try {
            socket = new WebSocket(screenshotStreamUrl(vm))
          } catch {
            reconnect()
            return
          }
          socket.binaryType = 'blob'
          socket.onmessage = event => {
            if (stopped) return
            if (typeof event.data === 'string') {
              try {
                const message = JSON.parse(event.data)
                if (message?.ok === false) {
                  fatal = true
                  try { socket.close() } catch { /* already closed */ }
                } else if (message?.type === 'pointer' && typeof onPointer === 'function') {
                  onPointer(message.pointer ?? null)
                }
              } catch { /* not our control message */ }
              return
            }
            failures = 0
            const next = URL.createObjectURL(event.data)
            clearObjectUrl()
            objectUrl = next
            setFrameUrl(next)
          }
          socket.onerror = () => {}
          socket.onclose = () => {
            socket = undefined
            reconnect()
          }
        }
        connect()
        return () => {
          stopped = true
          window.clearTimeout(retryTimer)
          if (socket) {
            socket.onclose = null
            socket.onmessage = null
            socket.onerror = null
            try { socket.close() } catch { /* already closed */ }
          }
          clearObjectUrl()
        }
      }, [vm.id, vm.owner_session, enabled, onPointer])
      return enabled ? frameUrl : null
    }

    // The thumbnail is a 4:3 box with `object-fit: contain`, so the VM frame
    // can be letterboxed. Map guest pixel coordinates through that scale before
    // positioning the feedback pointer (the pointer is not an input device).
    function pointerOverlayPosition(pointer, imageSize, boxAspect = 4 / 3) {
      if (!pointer || !imageSize) return null
      const width = imageSize.width
      const height = imageSize.height
      if (!Number.isFinite(width) || !Number.isFinite(height) || width <= 0 || height <= 0) return null
      if (!Number.isFinite(pointer.x) || !Number.isFinite(pointer.y)) return null
      if (pointer.x < 0 || pointer.y < 0 || pointer.x >= width || pointer.y >= height) return null
      const imageAspect = width / height
      if (!Number.isFinite(imageAspect) || imageAspect <= 0 || !Number.isFinite(boxAspect) || boxAspect <= 0) return null
      let contentWidth = 1
      let contentHeight = 1
      if (imageAspect > boxAspect) contentHeight = boxAspect / imageAspect
      else contentWidth = imageAspect / boxAspect
      const offsetX = (1 - contentWidth) / 2
      const offsetY = (1 - contentHeight) / 2
      return {
        left: (offsetX + (pointer.x / width) * contentWidth) * 100,
        top: (offsetY + (pointer.y / height) * contentHeight) * 100,
      }
    }

    // Inverse of pointerOverlayPosition for a click on a letterboxed preview.
    // The browser sends `object-fit: contain`, so clicks in the side bars are
    // not guest coordinates and produce null.
    function guestPointFromPointer(clientX, clientY, box, imageSize) {
      if (!box || !imageSize || typeof clientX !== 'number' || typeof clientY !== 'number') return null
      const width = imageSize.width
      const height = imageSize.height
      const boxWidth = box.width
      const boxHeight = box.height
      if (![width, height, boxWidth, boxHeight].every(value => Number.isFinite(value) && value > 0)) return null
      const imageAspect = width / height
      const boxAspect = boxWidth / boxHeight
      let contentWidth = 1
      let contentHeight = 1
      if (imageAspect > boxAspect) contentHeight = boxAspect / imageAspect
      else contentWidth = imageAspect / boxAspect
      const offsetX = (1 - contentWidth) / 2
      const offsetY = (1 - contentHeight) / 2
      const normalizedX = ((clientX - box.left) / boxWidth - offsetX) / contentWidth
      const normalizedY = ((clientY - box.top) / boxHeight - offsetY) / contentHeight
      if (normalizedX < 0 || normalizedX > 1 || normalizedY < 0 || normalizedY > 1) return null
      return {
        x: Math.min(width - 1, Math.max(0, Math.floor(normalizedX * width))),
        y: Math.min(height - 1, Math.max(0, Math.floor(normalizedY * height))),
      }
    }

    function vmCapabilities(vm, backends) {
      if (vm?.backend_capabilities) return vm.backend_capabilities
      const entry = Array.isArray(backends) ? backends.find(item => item?.id === vm?.backend) : undefined
      return entry?.capabilities ?? {}
    }

    function sessionMachines(data, sessionId) {
      if (!data || typeof data !== 'object') return []
      if (Array.isArray(data.session_vms)) return data.session_vms
      const all = Array.isArray(data.vms) ? data.vms : []
      return all.filter(vm => typeof sessionId !== 'string' || sessionId === '' || vm.owner_session === sessionId)
    }

    function backendName(value, backends, t) {
      const id = typeof value === 'string' ? value : value?.id
      if (typeof id !== 'string' || id === '') return '---'
      const key = `backend.name.${id}`
      const translated = t(key)
      if (typeof translated === 'string' && translated !== key) return translated
      const entry = typeof value === 'object' && value !== null
        ? value
        : (Array.isArray(backends) ? backends.find(item => item?.id === id) : undefined)
      return entry?.display_name ?? entry?.id ?? id
    }

    function backendSourceLabel(source, t) {
      const key = `backend.source.${typeof source === 'string' ? source : 'default'}`
      const translated = t(key)
      return typeof translated === 'string' && translated !== key ? translated : (source ?? '---')
    }

    // One shared polling cache per Session. The big view, right panel, header
    // badge and all environment rows subscribe to the same snapshot, so adding
    // the GUIs does not multiply kernel invocations.
    const EMPTY_SESSION_SNAPSHOT = Object.freeze({
      loading: true,
      data: null,
      error: null,
      receivedAt: 0,
      selectedVmId: null,
    })

    function createVmStore() {
      const entries = new Map()
      const ensure = session => {
        let entry = entries.get(session)
        if (entry === undefined) {
          entry = {
            snapshot: EMPTY_SESSION_SNAPSHOT,
            listeners: new Set(),
            timer: null,
            inflight: null,
          }
          entries.set(session, entry)
        }
        return entry
      }
      const refresh = async (session, force = false) => {
        const entry = ensure(session)
        while (entry.inflight !== null) {
          if (!force) return entry.inflight
          try { await entry.inflight } catch { /* reported in the snapshot */ }
        }
        const run = (async () => {
          try {
            // Session GUIs only need the effective backend, this Session's
            // visible VMs and the backend catalog. The management panel keeps
            // the full response (all VMs, presets, grants and audit).
            const data = await readState(session, true)
            entry.snapshot = {
              loading: false, data, error: null, receivedAt: Date.now(),
              selectedVmId: entry.snapshot.selectedVmId ?? null,
            }
          } catch (failure) {
            entry.snapshot = {
              loading: false,
              data: entry.snapshot.data,
              error: String(failure?.message ?? failure),
              receivedAt: Date.now(),
              selectedVmId: entry.snapshot.selectedVmId ?? null,
            }
          }
          for (const listener of [...entry.listeners]) {
            try { listener() } catch { /* a sibling view must not break polling */ }
          }
          return entry.snapshot
        })()
        entry.inflight = run
        try {
          return await run
        } finally {
          if (entry.inflight === run) entry.inflight = null
        }
      }
      const subscribe = (session, listener) => {
        const entry = ensure(session)
        entry.listeners.add(listener)
        if (entry.listeners.size === 1 && session !== '') {
          void refresh(session)
          if (typeof window !== 'undefined' && typeof window.setInterval === 'function') {
            entry.timer = window.setInterval(() => { void refresh(session) }, POLL_MS)
          }
        }
        return () => {
          entry.listeners.delete(listener)
          if (entry.listeners.size === 0 && entry.timer !== null) {
            window.clearInterval(entry.timer)
            entry.timer = null
          }
        }
      }
      const getSnapshot = session => ensure(session).snapshot
      // The big view and right sidebar share which machine is being watched.
      // Selection is per browser tab/session, not kernel state.
      const selectVm = (session, vmId) => {
        const entry = ensure(session)
        if (entry.snapshot.selectedVmId === vmId) return
        entry.snapshot = { ...entry.snapshot, selectedVmId: vmId }
        for (const listener of [...entry.listeners]) {
          try { listener() } catch { /* a sibling view must not break selection */ }
        }
      }
      return { refresh, subscribe, getSnapshot, selectVm }
    }

    function useSessionVm(vmStore, sessionId) {
      const session = typeof sessionId === 'string' ? sessionId : ''
      const subscribe = useCallback(listener => vmStore.subscribe(session, listener), [vmStore, session])
      const getSnapshot = useCallback(() => vmStore.getSnapshot(session), [vmStore, session])
      return useSyncExternalStore(subscribe, getSnapshot, getSnapshot)
    }

    function formatSeconds(total) {
      if (typeof total !== 'number' || !Number.isFinite(total)) return '---'
      const clamped = Math.max(0, Math.round(total))
      const hours = Math.floor(clamped / 3600)
      const minutes = Math.floor((clamped % 3600) / 60)
      const seconds = clamped % 60
      if (hours > 0) return `${hours}h ${String(minutes).padStart(2, '0')}m`
      if (minutes > 0) return `${minutes}m ${String(seconds).padStart(2, '0')}s`
      return `${seconds}s`
    }

    function formatBytes(bytes) {
      if (typeof bytes !== 'number' || !Number.isFinite(bytes) || bytes <= 0) return '---'
      const units = ['B', 'KB', 'MB', 'GB', 'TB']
      let value = bytes
      let unit = 0
      while (value >= 1024 && unit < units.length - 1) {
        value /= 1024
        unit += 1
      }
      return `${value.toFixed(value >= 10 || unit === 0 ? 0 : 1)} ${units[unit]}`
    }

    function stateLabel(t, state) {
      const key = `state.${state}`
      const label = t(key)
      return label === key ? state ?? '---' : label
    }

    // ------------------------------------------------------------- components
    function StateDot({ state }) {
      return h('span', { className: 'dsvmb_dot', 'data-state': state ?? 'unknown' })
    }

    function VmCard({ vm, t, busy, now, nonce, backends, onAct, onCapture, pointerFeedback }) {
      const remaining = typeof vm.remaining_seconds === 'number' ? vm.remaining_seconds - (Date.now() - now) / 1000 : undefined
      const expired = vm.expired === true || (typeof remaining === 'number' && remaining <= 0)
      // `vm list` intentionally omits per-VM capabilities to keep polling cheap.
      // Fall back to the backend catalog already present in the state response
      // so the card's screenshot/action affordances match the backend actually
      // serving this VM. An explicit per-VM override still wins.
      const backend = Array.isArray(backends) ? backends.find(entry => entry?.id === vm.backend) : undefined
      const caps = vm.backend_capabilities ?? backend?.capabilities ?? {}
      const canCapture = caps.screenshot !== undefined && caps.screenshot !== 'none'
      const [livePointer, setLivePointer] = useState(undefined)
      const [imageSize, setImageSize] = useState(null)
      const pointerStamp = pointerFeedback?.updated_at ?? 0
      useEffect(() => { setLivePointer(undefined) }, [vm.id])
      useEffect(() => {
        setLivePointer(current => {
          if (pointerFeedback && (current === undefined || current === null
              || typeof current.updated_at !== 'number' || current.updated_at < pointerStamp)) {
            return undefined
          }
          return current
        })
      }, [pointerStamp, pointerFeedback])
      const liveFrame = useScreenshotStream(vm, canCapture && vm.state === 'running', setLivePointer)
      const pointer = livePointer === undefined ? pointerFeedback : livePointer
      const pointerPosition = pointer && pointer.expires_at > now
        ? pointerOverlayPosition(pointer, imageSize)
        : null
      const pointerNode = pointerPosition === null ? null : h('span', {
        key: `${pointer.updated_at}:${pointer.gesture?.kind ?? 'move'}`,
        className: 'dsvmb_pointer',
        'data-gesture': pointer.gesture?.kind ?? 'move',
        'aria-hidden': 'true',
        style: { left: `${pointerPosition.left}%`, top: `${pointerPosition.top}%` },
      },
      h('span', { className: 'dsvmb_pointerRing' }),
      h('svg', { className: 'dsvmb_pointerIcon', viewBox: '0 0 24 24', focusable: 'false' },
        h('path', {
          d: 'M4 2 L4 19 L9 15 L12.8 22 L16 20.4 L12.2 13.8 L18.5 12.5 Z',
          fill: 'var(--dsw-alias-brand-primary,#3488ff)',
          stroke: '#fff',
          strokeWidth: '1.3',
          strokeLinejoin: 'round',
        })))
      return h('article', { className: 'dsvmb_card' },
        h('div', { className: 'dsvmb_thumb' },
          canCapture
            ? h(React.Fragment, null,
                h('img', {
                  src: liveFrame ?? screenshotUrl(vm, nonce),
                  alt: vm.name,
                  loading: 'lazy',
                  onLoad: event => {
                    const target = event?.currentTarget
                    if (target && target.naturalWidth > 0 && target.naturalHeight > 0) {
                      setImageSize({ width: target.naturalWidth, height: target.naturalHeight })
                    }
                  },
                }),
                pointerNode)
            : h('div', { className: 'dsvmb_thumbEmpty' }, t('note.screenshot_unavailable'))),
        h('div', { className: 'dsvmb_cardBody' },
          h('div', { className: 'dsvmb_name', title: vm.name }, vm.name),
          h('div', { className: 'dsvmb_meta' },
            h(StateDot, { state: vm.state }),
            h('span', null, stateLabel(t, vm.state)),
            h('span', { className: 'dsvmb_badge', 'data-kind': vm.disposition },
              vm.disposition === 'sandbox' ? t('label.sandbox') : t('label.persistent'))),
          h('div', { className: 'dsvmb_meta' },
            vm.disposition === 'sandbox'
              ? h('span', null,
                  t('label.remaining_inline'),
                  h('span', { className: 'dsvmb_num' }, expired ? '---' : formatSeconds(remaining)))
              : h('span', null, t('label.no_expiry')),
            h('span', { className: 'dsvmb_mono' }, vm.id)),
          h('div', { className: 'dsvmb_rowActions' },
            h('button', {
              className: 'dsvmb_btn',
              disabled: busy !== '' || expired,
              onClick: () => onAct(vm, vm.state === 'running' ? 'stop' : 'start'),
            }, vm.state === 'running' ? t('action.stop') : t('action.start')),
            h('button', {
              className: 'dsvmb_btn',
              disabled: busy !== '' || vm.state !== 'running',
              onClick: () => onAct(vm, 'shutdown'),
            }, t('action.shutdown')),
            canCapture
              ? h('button', { className: 'dsvmb_btn', disabled: busy !== '', onClick: () => onCapture(vm) }, t('action.capture'))
              : null)),
      )
    }

    function Empty({ text }) {
      return h('div', { className: 'dsvmb_empty' }, text)
    }

    function VmTable({ vms, t, busy, now, onAct }) {
      if (vms.length === 0) return h(Empty, { text: t('empty.vms') })
      return h('table', { className: 'dsvmb_table' },
        h('thead', null,
          h('tr', null,
            h('th', null, t('label.owner')),
            h('th', null, t('label.id')),
            h('th', null, t('tab.list')),
            h('th', null, t('label.backend')),
            h('th', null, t('label.remaining')),
            h('th', null, t('label.purpose')),
            h('th', null, ''))),
        h('tbody', null, vms.map(vm => {
          const remaining = typeof vm.remaining_seconds === 'number'
            ? vm.remaining_seconds - (Date.now() - now) / 1000
            : undefined
          return h('tr', { key: vm.id },
            h('td', { className: 'dsvmb_mono' }, vm.owner_session ?? '---'),
            h('td', { className: 'dsvmb_mono' }, vm.id),
            h('td', null,
              h('div', { style: { display: 'flex', gap: 6, alignItems: 'center' } },
                h(StateDot, { state: vm.state }),
                vm.name)),
            h('td', null, vm.backend ?? '---'),
            h('td', null,
              vm.disposition === 'sandbox'
                ? h('span', { className: 'dsvmb_num' },
                    typeof remaining === 'number' && remaining > 0 ? formatSeconds(remaining) : '---')
                : t('label.no_expiry')),
            h('td', null, vm.last_purpose ?? '---'),
            h('td', null,
              h('div', { className: 'dsvmb_rowActions' },
                h('button', {
                  className: 'dsvmb_btn',
                  disabled: busy !== '',
                  onClick: () => onAct(vm, vm.state === 'running' ? 'stop' : 'start'),
                }, vm.state === 'running' ? t('action.stop') : t('action.start')),
                h('button', {
                  className: 'dsvmb_btn',
                  'data-tone': 'danger',
                  disabled: busy !== '',
                  onClick: () => onAct(vm, 'delete'),
                }, t('action.delete')))))
        })))
    }

    function PresetTable({ presets, t }) {
      if (presets.length === 0) return h(Empty, { text: t('empty.presets') })
      return h('table', { className: 'dsvmb_table' },
        h('thead', null,
          h('tr', null,
            h('th', null, t('label.id')),
            h('th', null, t('label.title')),
            h('th', null, 'OS'),
            h('th', null, t('label.size')),
            h('th', null, t('label.refs')),
            h('th', null, t('label.tags')))),
        h('tbody', null, presets.map(preset => h('tr', { key: preset.id },
          h('td', { className: 'dsvmb_mono' }, preset.id),
          h('td', null,
            h('div', null, preset.title ?? '---'),
            h('div', { className: 'dsvmb_note', style: { margin: 0 } }, preset.summary ?? '')),
          h('td', null, `${preset.os ?? '---'} / ${preset.arch ?? '---'}`),
          h('td', null, formatBytes(preset.size_bytes)),
          h('td', { className: 'dsvmb_num' }, String(preset.vm_refs ?? 0)),
          h('td', null, (preset.tags ?? []).join(', ') || '---')))))
    }

    const SETUP_FIELDS_BY_BACKEND = {
      pve: {
        note: 'setup.pve_note',
        fields: [
          {
            name: 'endpoint',
            type: 'text',
            label: 'setup.endpoint',
            placeholder: 'setup.placeholder_endpoint',
            hint: 'setup.optional',
          },
          {
            name: 'token',
            type: 'password',
            label: 'setup.token',
            placeholder: 'setup.placeholder_token',
            hint: 'setup.token_hint',
            secret: true,
          },
          {
            name: 'node',
            type: 'text',
            label: 'setup.node',
            placeholder: 'setup.placeholder_node',
            hint: 'setup.optional',
          },
          {
            name: 'storage',
            type: 'text',
            label: 'setup.storage',
            placeholder: 'setup.placeholder_storage',
            hint: 'setup.optional',
          },
          {
            name: 'import-storage',
            type: 'text',
            label: 'setup.import_storage',
            placeholder: 'setup.placeholder_import_storage',
            hint: 'setup.import_storage_hint',
          },
          {
            name: 'bridge',
            type: 'text',
            label: 'setup.bridge',
            placeholder: 'setup.placeholder_bridge',
            hint: 'setup.optional',
          },
          { name: 'insecure', type: 'checkbox', label: 'setup.insecure' },
        ],
      },
      hyperv: {
        note: 'setup.hyperv_note',
        fields: [
          {
            name: 'endpoint',
            type: 'text',
            label: 'setup.endpoint',
            placeholder: 'setup.placeholder_remote_endpoint',
            hint: 'setup.optional',
          },
        ],
      },
      qemu: {
        note: 'setup.local_note',
        fields: [
          {
            name: 'endpoint',
            type: 'text',
            label: 'setup.endpoint',
            placeholder: 'setup.placeholder_remote_endpoint',
            hint: 'setup.optional',
          },
        ],
      },
      vmware: {
        note: 'setup.local_note',
        fields: [
          {
            name: 'endpoint',
            type: 'text',
            label: 'setup.endpoint',
            placeholder: 'setup.placeholder_remote_endpoint',
            hint: 'setup.optional',
          },
        ],
      },
      virtualbox: {
        note: 'setup.local_note',
        fields: [
          {
            name: 'endpoint',
            type: 'text',
            label: 'setup.endpoint',
            placeholder: 'setup.placeholder_remote_endpoint',
            hint: 'setup.optional',
          },
        ],
      },
    }
    const SETUP_NO_REMOTE = { note: 'setup.no_remote_note', fields: [] }

    // Capability badges read like plain language: the label comes from the
    // dictionary and boolean values render as yes/no instead of true/false.
    function capabilityValueText(value, t) {
      if (value === true) return t('label.yes')
      if (value === false) return t('label.no')
      if (value === undefined || value === null) return '---'
      return String(value)
    }

    const CAP_SUMMARY_FIELDS = [
      ['cap.create', 'create'],
      ['cap.configure', 'configure'],
      ['cap.snapshot', 'snapshot'],
      ['cap.remote_connect', 'remote_connect'],
      ['cap.screen', 'screenshot'],
      ['cap.input', 'input'],
      ['cap.preset_clone', 'sandbox_disks'],
    ]

    function backendCapabilitySummary(caps, t) {
      if (caps === null || typeof caps !== 'object') return '---'
      return CAP_SUMMARY_FIELDS
        .map(([labelKey, field]) => `${t(labelKey)}=${capabilityValueText(caps[field], t)}`)
        .join(' · ')
    }

    function BackendTab({ data, t, onRefresh }) {
      const backend = data.backend ?? {}
      const caps = backend.capabilities ?? {}
      const required = backend.required_privilege ?? {}
      const backends = Array.isArray(data.backends) ? data.backends : []
      const activeId = typeof backend.id === 'string' ? backend.id : ''
      const [selected, setSelected] = useState(() => activeId || (backends[0]?.id ?? ''))
      const [saving, setSaving] = useState(false)
      const [saveError, setSaveError] = useState(null)
      const [saved, setSaved] = useState(null)
      const fieldRefs = useRef({})
      const alive = useRef(true)

      useEffect(() => {
        alive.current = true
        return () => { alive.current = false }
      }, [])

      const selectBackend = useCallback(id => {
        setSelected(id)
        setSaveError(null)
        setSaved(null)
      }, [])

      const save = useCallback(async () => {
        if (saving) return
        if (selected === '') {
          setSaveError(t('setup.need_backend'))
          setSaved(null)
          return
        }
        const config = SETUP_FIELDS_BY_BACKEND[selected] ?? SETUP_NO_REMOTE
        const payload = { backend: selected }
        const refs = fieldRefs.current ?? {}
        for (const field of config.fields) {
          const element = refs[field.name]
          if (element === undefined || element === null) continue
          if (field.type === 'checkbox') {
            payload[field.name] = Boolean(element.checked)
          } else {
            const value = String(element.value ?? '').trim()
            if (value !== '') payload[field.name] = value
          }
        }
        // Clear the secret DOM input as soon as it has been copied into the
        // request payload; it is never stored in React state.
        for (const field of config.fields) {
          if (!field.secret) continue
          const element = refs[field.name]
          if (element !== undefined && element !== null) element.value = ''
        }
        setSaving(true)
        setSaveError(null)
        setSaved(null)
        let succeeded = false
        try {
          const result = await postBackendSetup(payload)
          succeeded = true
          await onRefresh?.()
          if (alive.current) {
            const warnings = Array.isArray(result?.warnings)
              ? result.warnings.filter(item => typeof item === 'string')
              : []
            setSaved({ backend: result?.active_backend ?? selected, warnings })
          }
        } catch (failure) {
          if (alive.current) setSaveError(String(failure?.message ?? failure))
        } finally {
          const currentRefs = fieldRefs.current ?? {}
          for (const field of config.fields) {
            const element = currentRefs[field.name]
            if (element === undefined || element === null) continue
            if (field.secret) element.value = ''
            else if (succeeded && field.type === 'checkbox') element.checked = false
            else if (succeeded) element.value = ''
          }
          if (alive.current) setSaving(false)
        }
      }, [onRefresh, saving, selected, t])

      const rows = [
        ['cap.create', caps.create],
        ['cap.configure', caps.configure],
        ['cap.snapshot', caps.snapshot],
        ['cap.remote_connect', caps.remote_connect],
        ['cap.screen', caps.screenshot],
        ['cap.input', caps.input],
        ['cap.preset_clone', caps.sandbox_disks],
      ]
      const options = backends.length > 0 ? backends : (backend.id ? [backend] : [])
      const setupConfig = SETUP_FIELDS_BY_BACKEND[selected] ?? SETUP_NO_REMOTE
      return h('div', null,
        h('dl', { className: 'dsvmb_kv' },
          h('dt', null, t('label.backend')),
          h('dd', null,
            `${backend.display_name ?? backend.id ?? '---'}`,
            backend.implemented === false ? ` (${t('label.implemented')}: ${t('label.no')})` : '',
            backend.available === false ? ` — ${backend.reason ?? t('label.available') + ': ' + t('label.no')}` : ''),
          h('dt', null, t('label.token')),
          h('dd', null, data.token?.level ?? '---'),
          h('dt', null, t('label.sandbox_only')),
          h('dd', null, data.sandbox_only ? t('label.yes') : t('label.no'))),
        h('div', { className: 'dsvmb_sectionTitle' }, t('label.capability')),
        h('div', { className: 'dsvmb_caps' }, rows.map(([name, value]) => h('span', {
          key: name,
          className: 'dsvmb_badge',
          title: `${t(name)}: ${capabilityValueText(value, t)}`,
        },
          h('span', null, t(name)),
          h('span', null, ': '),
          h('span', { className: 'dsvmb_mono' }, capabilityValueText(value, t))))),
        h('div', { className: 'dsvmb_sectionTitle' }, t('label.required')),
        h('div', { className: 'dsvmb_caps' },
          ['create', 'configure', 'destroy', 'screenshot', 'input', 'connect'].map(op => h('span', {
            key: op,
            className: 'dsvmb_badge',
          },
            h('span', { className: 'dsvmb_mono' }, op),
            h('span', null, ': '),
            h('span', { className: 'dsvmb_mono' }, required[op] ?? '---')))),
        h('p', { className: 'dsvmb_note' }, t('note.backend_hint')),
        h('div', { className: 'dsvmb_wizard' },
          h('div', { className: 'dsvmb_sectionTitle', style: { marginTop: 0 } }, t('setup.title')),
          h('div', { className: 'dsvmb_field' },
            h('label', null, t('setup.select')),
            options.length === 0
              ? h('div', { className: 'dsvmb_hint' }, '---')
              : h('div', { className: 'dsvmb_backendList', role: 'radiogroup', 'aria-label': t('setup.select') },
                  options.map(entry => h('label', {
                    key: entry.id,
                    className: 'dsvmb_backendOption',
                    'data-selected': selected === entry.id,
                  },
                    h('input', {
                      type: 'radio',
                      name: 'dsvmb-backend',
                      value: entry.id,
                      checked: selected === entry.id,
                      disabled: saving,
                      onChange: () => selectBackend(entry.id),
                    }),
                    h('div', { className: 'dsvmb_backendInfo' },
                      h('div', { className: 'dsvmb_backendLine' },
                        h('span', { className: 'dsvmb_name' }, entry.display_name ?? entry.id),
                        h('span', { className: 'dsvmb_mono' }, entry.id),
                        entry.active === true
                          ? h('span', { className: 'dsvmb_badge' }, t('label.active'))
                          : null,
                        h('span', { className: 'dsvmb_badge' },
                          `${t('label.available')}: ${entry.available ? t('label.yes') : t('label.no')}`),
                        h('span', { className: 'dsvmb_badge' },
                          `${t('label.implemented')}: ${entry.implemented ? t('label.yes') : t('label.no')}`)),
                      h('div', { className: 'dsvmb_backendReason' },
                        `${t('label.modes')}: ${(entry.modes ?? []).join(', ') || '---'}`),
                      entry.available === false && typeof entry.reason === 'string' && entry.reason !== ''
                        ? h('div', { className: 'dsvmb_backendReason' },
                            `${t('label.reason')}: ${entry.reason}`)
                        : null,
                      h('div', { className: 'dsvmb_hint' },
                        `${t('label.capability_summary')}: ${backendCapabilitySummary(entry.capabilities, t)}`)))))),
          h('div', { className: 'dsvmb_sectionTitle', style: { marginTop: 12 } }, t('setup.fields')),
          h('div', { className: 'dsvmb_hint' }, t(setupConfig.note)),
          setupConfig.fields.length > 0
            ? h('div', { className: 'dsvmb_form' },
                setupConfig.fields.map(field => field.type === 'checkbox'
                  ? h('label', { key: field.name, className: 'dsvmb_check' },
                      h('input', {
                        ref: element => { fieldRefs.current[field.name] = element },
                        type: 'checkbox',
                        disabled: saving,
                      }),
                      h('span', null, t(field.label)))
                  : h('div', { key: field.name, className: 'dsvmb_field' },
                      h('label', { htmlFor: `dsvmb-setup-${field.name}` }, t(field.label)),
                      h('input', {
                        id: `dsvmb-setup-${field.name}`,
                        ref: element => { fieldRefs.current[field.name] = element },
                        type: field.type,
                        placeholder: t(field.placeholder),
                        autoComplete: 'off',
                        spellCheck: false,
                        disabled: saving,
                      }),
                      field.hint
                        ? h('div', { className: 'dsvmb_hint' }, t(field.hint))
                        : null)))
            : null,
          saveError !== null
            ? h('p', { className: 'dsvmb_error', role: 'alert', style: { margin: '10px 0 0' } },
                `${t('setup.failed')}: ${saveError}`)
            : null,
          saved !== null
            ? h('div', { className: 'dsvmb_success', role: 'status', style: { margin: '10px 0 0' } },
                t('setup.saved'),
                saved.warnings.length > 0
                  ? h('div', null,
                      h('div', { className: 'dsvmb_hint' }, t('setup.warnings')),
                      h('ul', null, saved.warnings.map((warning, index) => h('li', { key: index }, warning))))
                  : null)
            : null,
          h('div', { className: 'dsvmb_wizardActions' },
            h('button', {
              className: 'dsvmb_btn',
              type: 'button',
              disabled: saving || selected === '',
              onClick: () => { void save() },
            }, saving ? t('setup.saving') : t('setup.save')))),
        Array.isArray(data.backends) && data.backends.length > 0
          ? h('div', null,
              h('div', { className: 'dsvmb_sectionTitle' }, t('setup.select')),
              h('table', { className: 'dsvmb_table' },
                h('thead', null,
                  h('tr', null,
                    h('th', null, t('label.id')),
                    h('th', null, t('label.name')),
                    h('th', null, t('label.available')),
                    h('th', null, t('label.implemented')),
                    h('th', null, t('label.modes')),
                    h('th', null, t('label.reason')))),
                h('tbody', null, data.backends.map(entry => h('tr', { key: entry.id },
                  h('td', { className: 'dsvmb_mono' }, entry.id),
                  h('td', null, entry.display_name ?? '---'),
                  h('td', null, entry.available ? t('label.yes') : t('label.no')),
                  h('td', null, entry.implemented ? t('label.yes') : t('label.no')),
                  h('td', null, (entry.modes ?? []).join(', ') || '---'),
                  h('td', null, entry.reason || '---'))))))
          : null)
    }

    function GrantsTab({ grants, t }) {
      if (grants.length === 0) return h(Empty, { text: t('empty.grants') })
      return h('div', null,
        h('table', { className: 'dsvmb_table' },
          h('thead', null,
            h('tr', null,
              h('th', null, t('label.owner')),
              h('th', null, t('label.grantee')),
              h('th', null, t('label.scope')),
              h('th', null, t('label.until')),
              h('th', null, ''))),
          h('tbody', null, grants.map(grant => h('tr', { key: grant.id },
            h('td', { className: 'dsvmb_mono' }, grant.owner_session ?? '---'),
            h('td', { className: 'dsvmb_mono' }, grant.grantee_session ?? '---'),
            h('td', { className: 'dsvmb_mono' }, grant.vm_id ?? t('label.all_vms')),
            h('td', { className: 'dsvmb_mono' }, grant.until ?? '---'),
            h('td', null, grant.expired ? h('span', { className: 'dsvmb_badge' }, t('label.expired')) : null))))),
        h('p', { className: 'dsvmb_note' }, t('note.grants_hint')))
    }

    function AuditTab({ records, t }) {
      if (records.length === 0) return h(Empty, { text: t('empty.audit') })
      return h('table', { className: 'dsvmb_table' },
        h('thead', null,
          h('tr', null,
            h('th', null, t('label.time')),
            h('th', null, t('label.operation')),
            h('th', null, t('label.session')),
            h('th', null, t('label.purpose')),
            h('th', null, t('label.vm')))),
        h('tbody', null, records.map(record => h('tr', { key: record.id },
          h('td', { className: 'dsvmb_mono' }, record.ts ?? '---'),
          h('td', { className: 'dsvmb_mono' }, record.op ?? '---'),
          h('td', { className: 'dsvmb_mono' }, record.session ?? '---'),
          h('td', null, record.purpose || '---'),
          h('td', { className: 'dsvmb_mono' }, record.vm_id ?? '---')))))
    }

    function VmsPanel(props) {
      const t = props.t ?? (key => key)
      const viewer = typeof props.sessionId === 'string' && props.sessionId !== '' ? props.sessionId : 'ui:console'
      const [tab, setTab] = useState('monitor')
      const [data, setData] = useState(null)
      const [error, setError] = useState(null)
      const [loading, setLoading] = useState(true)
      const [busy, setBusy] = useState('')
      const [nonce, setNonce] = useState(() => Date.now())
      const [now, setNow] = useState(() => Date.now())
      const alive = useRef(true)

      const refresh = useCallback(async () => {
        try {
          const next = await readState(viewer)
          if (!alive.current) return
          setData(next)
          setError(null)
          setNonce(Date.now())
        } catch (failure) {
          if (!alive.current) return
          setError(String(failure?.message ?? failure))
        } finally {
          if (alive.current) setLoading(false)
        }
      }, [viewer])

      useEffect(() => {
        alive.current = true
        void refresh()
        const poll = window.setInterval(() => { void refresh() }, POLL_MS)
        const tick = window.setInterval(() => { setNow(Date.now()) }, 1000)
        return () => {
          alive.current = false
          window.clearInterval(poll)
          window.clearInterval(tick)
        }
      }, [refresh])

      const act = useCallback(async (vm, action) => {
        setBusy(`${vm.id}:${action}`)
        setError(null)
        try {
          await postAction({ session: vm.owner_session, action, id: vm.id })
          await refresh()
        } catch (failure) {
          setError(String(failure?.message ?? failure))
        } finally {
          if (alive.current) setBusy('')
        }
      }, [refresh])

      const capture = useCallback(async vm => {
        setBusy(`${vm.id}:capture`)
        try {
          setNonce(Date.now())
          await refresh()
        } finally {
          if (alive.current) setBusy('')
        }
      }, [refresh])

      const vms = Array.isArray(data?.vms) ? data.vms : []
      const pointerList = Array.isArray(data?.pointer_feedback) ? data.pointer_feedback : []
      const presets = Array.isArray(data?.presets) ? data.presets : []
      const grants = Array.isArray(data?.grants) ? data.grants : []
      const records = Array.isArray(data?.audit) ? data.audit : []

      const body = useMemo(() => {
        if (loading) return h(Empty, { text: t('loading') })
        if (tab === 'monitor') {
          return vms.length === 0
            ? h(Empty, { text: t('empty.monitor') })
            : h('div', null,
                h('div', { className: 'dsvmb_grid' },
                  vms.map(vm => h(VmCard, {
                    key: vm.id,
                    vm,
                    t,
                    busy,
                    now,
                    nonce,
                    backends: data?.backends,
                    onAct: act,
                    onCapture: capture,
                    pointerFeedback: pointerList.find(item => item?.vm_id === vm.id) ?? null,
                  }))),
                pointerList.length > 0
                  ? h('p', { className: 'dsvmb_note', style: { margin: '10px 2px 0' } },
                      t('note.pointer_hint'))
                  : null)
        }
        if (tab === 'list') return h(VmTable, { vms, t, busy, now, onAct: act })
        if (tab === 'presets') return h(PresetTable, { presets, t })
        if (tab === 'backend') return h(BackendTab, { data: data ?? {}, t, onRefresh: refresh })
        if (tab === 'grants') return h(GrantsTab, { grants, t })
        return h(AuditTab, { records, t })
      }, [tab, vms, pointerList, presets, grants, records, data, loading, busy, now, nonce, t, act, capture, refresh])

      return h('section', { className: 'dsvmb_panel' },
        h('header', { className: 'dsvmb_head' },
          h('div', { style: { color: 'var(--dsw-alias-label-secondary)', paddingTop: 2 } }, h(VmMark, { size: 20 })),
          h('div', null,
            h('h1', { className: 'dsvmb_title' }, t('panel.title')),
            h('p', { className: 'dsvmb_sub' }, t('panel.subtitle'))),
          h('div', { className: 'dsvmb_headActions' },
            h('button', { className: 'dsvmb_btn', onClick: () => void refresh() }, t('action.refresh')))),
        h('nav', { className: 'dsvmb_tabs', role: 'tablist' },
          TABS.map(name => h('button', {
            key: name,
            className: 'dsvmb_tab',
            role: 'tab',
            'aria-selected': tab === name,
            onClick: () => setTab(name),
          }, t(`tab.${name}`)))),
        h('div', { className: 'dsvmb_body' },
          error !== null ? h('div', { className: 'dsvmb_error' }, `${t('error.title')}: ${error}`) : null,
          body))
    }

    // ---------------------------------------------------- session-scoped GUIs
    function useNow(intervalMs = 1000) {
      const [now, setNow] = useState(() => Date.now())
      useEffect(() => {
        if (typeof window === 'undefined' || typeof window.setInterval !== 'function') return undefined
        const timer = window.setInterval(() => setNow(Date.now()), intervalMs)
        return () => window.clearInterval(timer)
      }, [intervalMs])
      return now
    }

    async function submitVmAction(vmStore, sessionId, vm, action, extra) {
      const owner = typeof vm.owner_session === 'string' && vm.owner_session !== ''
        ? vm.owner_session
        : sessionId
      await postAction({ session: owner, action, id: vm.id, ...(extra ?? {}) })
      await vmStore.refresh(sessionId, true)
    }

    function VmScreen({
      vm, t, backends, pointerFeedback, now, nonce = 0,
      interactive = false, busy = false, onInput,
    }) {
      const caps = vmCapabilities(vm, backends)
      const canCapture = caps.screenshot !== undefined && caps.screenshot !== 'none'
      const running = vm?.state === 'running'
      const [imageSize, setImageSize] = useState(null)
      const [livePointer, setLivePointer] = useState(undefined)
      const [imageError, setImageError] = useState(false)
      const [imageRetry, setImageRetry] = useState(0)
      const pointerStamp = pointerFeedback?.updated_at ?? 0
      useEffect(() => { setImageSize(null) }, [vm.id])
      useEffect(() => { setLivePointer(undefined) }, [vm.id])
      useEffect(() => { setImageError(false) }, [vm.id])
      useEffect(() => {
        setLivePointer(current => {
          if (pointerFeedback && (current === undefined || current === null
              || typeof current.updated_at !== 'number' || current.updated_at < pointerStamp)) {
            return undefined
          }
          return current
        })
      }, [pointerStamp, pointerFeedback, vm.id])
      const liveFrame = useScreenshotStream(vm, canCapture && running, setLivePointer)
      useEffect(() => { setImageError(false) }, [liveFrame])
      const pointer = livePointer === undefined ? pointerFeedback : livePointer
      const pointerPosition = canCapture && running && pointer && pointer.expires_at > now
        ? pointerOverlayPosition(pointer, imageSize, 16 / 9)
        : null
      const pointerNode = pointerPosition === null ? null : h('span', {
        key: `${pointer.updated_at}:${pointer.gesture?.kind ?? 'move'}`,
        className: 'dsvmb_pointer',
        'data-gesture': pointer.gesture?.kind ?? 'move',
        'aria-hidden': 'true',
        style: { left: `${pointerPosition.left}%`, top: `${pointerPosition.top}%` },
      },
      h('span', { className: 'dsvmb_pointerRing' }),
      h('svg', { className: 'dsvmb_pointerIcon', viewBox: '0 0 24 24', focusable: 'false' },
        h('path', {
          d: 'M4 2 L4 19 L9 15 L12.8 22 L16 20.4 L12.2 13.8 L18.5 12.5 Z',
          fill: 'var(--dsw-alias-brand-primary,#3488ff)',
          stroke: '#fff',
          strokeWidth: '1.3',
          strokeLinejoin: 'round',
        })))

      const pointerReady = interactive && running && !busy && caps.input === 'full'
      const sendPointer = (event, button) => {
        if (!pointerReady) return
        const target = event?.currentTarget
        const point = target?.getBoundingClientRect
          ? guestPointFromPointer(event.clientX, event.clientY, target.getBoundingClientRect(), imageSize)
          : null
        if (point === null) return
        const input = { move: `${point.x},${point.y}`, click: button }
        if (button === 'left' && event.shiftKey) input.double_click = true
        if (typeof onInput === 'function') onInput(input)
      }

      let body
      if (!canCapture) {
        body = h('div', { className: 'dsvmb_screenEmpty' }, t('note.screenshot_unavailable'))
      } else if (!running) {
        body = h('div', { className: 'dsvmb_screenEmpty' },
          vm.state === 'paused' ? t('screen.paused') : t('screen.not_running'))
      } else if (imageError) {
        body = h('div', { className: 'dsvmb_screenEmpty', role: 'status' },
          h('span', null, t('screen.image_error')),
          h('button', {
            type: 'button', className: 'dsvmb_btn',
            onClick: () => {
              setImageError(false)
              setImageRetry(value => value + 1)
            },
          }, t('action.retry')))
      } else {
        body = h(React.Fragment, null,
          h('img', {
            key: `${vm.id}:${imageRetry}`,
            src: liveFrame ?? screenshotUrl(vm, `${nonce}.${imageRetry}`),
            alt: vm.name,
            loading: 'lazy',
            draggable: false,
            title: pointerReady ? t('screen.click_hint') : vm.name,
            onError: () => setImageError(true),
            onLoad: event => {
              const target = event?.currentTarget
              if (target && target.naturalWidth > 0 && target.naturalHeight > 0) {
                setImageSize({ width: target.naturalWidth, height: target.naturalHeight })
              }
            },
            onClick: pointerReady ? event => sendPointer(event, event.altKey ? 'middle' : 'left') : undefined,
            onContextMenu: pointerReady
              ? event => {
                  event.preventDefault()
                  sendPointer(event, 'right')
                }
              : undefined,
          }),
          pointerNode)
      }
      return h('div', {
        className: `dsvmb_screen${pointerReady ? ' dsvmb_screenInteractive' : ''}`,
        'data-screen-state': running ? 'running' : 'idle',
      },
      body,
      running && !imageError ? h('span', { className: 'dsvmb_screenLive' }, t('screen.live')) : null)
    }

    function SessionVmDashboard({ t, sessionId, vmStore, snapshot }) {
      const snap = snapshot ?? EMPTY_SESSION_SNAPSHOT
      const data = snap.data
      const backends = Array.isArray(data?.backends) ? data.backends : []
      const vms = sessionMachines(data, sessionId)
      const pointerList = Array.isArray(data?.pointer_feedback) ? data.pointer_feedback.filter(Boolean) : []
      const runningCount = vms.filter(vm => vm.state === 'running').length
      const fallbackVm = vms.find(vm => runningOrPaused(vm)) ?? vms[0] ?? null
      const [busy, setBusy] = useState('')
      const [confirmDeleteId, setConfirmDeleteId] = useState('')
      const [actionError, setActionError] = useState(null)
      const [backendBusy, setBackendBusy] = useState(false)
      const [inputText, setInputText] = useState('')
      const [captureTick, setCaptureTick] = useState(0)
      const now = useNow(1000)
      const selected = vms.find(vm => vm.id === snap.selectedVmId) ?? fallbackVm
      useEffect(() => { setConfirmDeleteId('') }, [selected?.id])
      const caps = selected ? vmCapabilities(selected, backends) : {}
      const pointer = selected
        ? pointerList.find(item => item?.vm_id === selected.id) ?? null
        : null
      const inputAvailable = caps.input !== undefined && caps.input !== 'none'
      const canCapture = caps.screenshot !== undefined && caps.screenshot !== 'none'
      const selectedExpired = selected?.expired === true
        || (typeof selected?.remaining_seconds === 'number' && selected.remaining_seconds <= 0)

      const act = async (vm, action, extra) => {
        if (!vm || busy !== '') return false
        setBusy(`${vm.id}:${action}`)
        setActionError(null)
        try {
          await submitVmAction(vmStore, sessionId, vm, action, extra)
          return true
        } catch (failure) {
          setActionError(String(failure?.message ?? failure))
          return false
        } finally {
          setBusy('')
        }
      }
      const pickBackend = async value => {
        if (backendBusy || typeof value !== 'string' || value === '') return
        setBackendBusy(true)
        setActionError(null)
        try {
          await postBackendUse({ session: sessionId, backend: value })
          await vmStore.refresh(sessionId, true)
        } catch (failure) {
          setActionError(String(failure?.message ?? failure))
        } finally {
          setBackendBusy(false)
        }
      }
      const followGlobal = async () => {
        if (backendBusy) return
        setBackendBusy(true)
        setActionError(null)
        try {
          await postBackendUse({ session: sessionId, clear: true })
          await vmStore.refresh(sessionId, true)
        } catch (failure) {
          setActionError(String(failure?.message ?? failure))
        } finally {
          setBackendBusy(false)
        }
      }
      const sendText = async () => {
        if (!selected || inputText === '' || busy !== '') return
        if (await act(selected, 'input', { input: { text: inputText } })) setInputText('')
      }

      const capture = async vm => {
        setCaptureTick(Date.now())
        await vmStore.refresh(sessionId, true)
      }

      const actionButtons = []
      if (selected) {
        const running = selected.state === 'running'
        const resumable = selected.state === 'paused' || selected.state === 'saved'
        if (running) {
          actionButtons.push(h('button', {
            key: 'pause', type: 'button', className: 'dsvmb_btn dsvmb_btnBig', disabled: busy !== '',
            title: t('action.pause_hint'),
            onClick: () => void act(selected, 'pause'),
          }, t('action.pause')))
          actionButtons.push(h('button', {
            key: 'stop', type: 'button', className: 'dsvmb_btn dsvmb_btnBig', disabled: busy !== '',
            title: t('action.stop_hint'),
            onClick: () => void act(selected, 'stop'),
          }, t('action.stop')))
          actionButtons.push(h('button', {
            key: 'shutdown', type: 'button', className: 'dsvmb_btn dsvmb_btnBig', disabled: busy !== '',
            title: t('action.shutdown_hint'),
            onClick: () => void act(selected, 'shutdown'),
          }, t('action.shutdown')))
        } else if (resumable) {
          actionButtons.push(h('button', {
            key: 'resume', type: 'button', className: 'dsvmb_btn dsvmb_btnBig', disabled: busy !== '' || selectedExpired,
            onClick: () => void act(selected, 'resume'),
          }, t('action.resume')))
          actionButtons.push(h('button', {
            key: 'stop', type: 'button', className: 'dsvmb_btn dsvmb_btnBig', disabled: busy !== '',
            title: t('action.stop_hint'),
            onClick: () => void act(selected, 'stop'),
          }, t('action.stop')))
        } else {
          actionButtons.push(h('button', {
            key: 'start', type: 'button', className: 'dsvmb_btn dsvmb_btnBig', disabled: busy !== '' || selectedExpired,
            onClick: () => void act(selected, 'start'),
          }, t('action.start')))
        }
        if (canCapture) {
          actionButtons.push(h('button', {
            key: 'capture', type: 'button', className: 'dsvmb_btn dsvmb_btnBig', disabled: busy !== '',
            onClick: () => void capture(selected),
          }, t('action.capture')))
        }
        if (confirmDeleteId === selected.id) {
          actionButtons.push(h('button', {
            key: 'delete-confirm', type: 'button', className: 'dsvmb_btn dsvmb_btnBig',
            'data-tone': 'danger', disabled: busy !== '',
            title: t('action.delete_hint'),
            onClick: () => { setConfirmDeleteId(''); void act(selected, 'delete') },
          }, t('action.delete_confirm')))
          actionButtons.push(h('button', {
            key: 'delete-cancel', type: 'button', className: 'dsvmb_btn dsvmb_btnBig',
            disabled: busy !== '',
            onClick: () => setConfirmDeleteId(''),
          }, t('action.cancel')))
        } else {
          actionButtons.push(h('button', {
            key: 'delete', type: 'button', className: 'dsvmb_btn dsvmb_btnBig',
            'data-tone': 'danger', disabled: busy !== '', title: t('action.delete_hint'),
            onClick: () => setConfirmDeleteId(selected.id),
          }, t('action.delete')))
        }
      }

      const header = h('header', { className: 'dsvmb_svHead' },
        h('div', { className: 'dsvmb_svHeading' },
          h('span', { className: 'dsvmb_svMark' }, h(VmMark, { size: 24 })),
          h('div', null,
            h('h2', { className: 'dsvmb_svTitle' }, t('view.title')),
            h('p', { className: 'dsvmb_svSub' }, t('view.subtitle')))),
        h('div', { className: 'dsvmb_svHeadMeta' },
          h('label', { className: 'dsvmb_svBackend' },
            h('span', null, t('backend.session_label')),
            h('select', {
              className: 'dsvmb_select',
              'aria-label': t('backend.session_label'),
              value: data?.backend?.id ?? '',
              disabled: backendBusy || backends.length === 0,
              onChange: event => void pickBackend(event.target.value),
            }, backends.map(entry => h('option', { key: entry.id, value: entry.id },
              backendName(entry, backends, t))))),
          data?.backend_source ? h('span', { className: 'dsvmb_srcBadge' },
            backendSourceLabel(data.backend_source, t)) : null,
          data?.backend_source === 'session'
            ? h('button', {
                type: 'button', className: 'dsvmb_btn',
                disabled: backendBusy,
                onClick: () => void followGlobal(),
              }, t('backend.follow_global'))
            : null,
          h('button', {
            type: 'button', className: 'dsvmb_btn',
            disabled: snap.loading,
            onClick: () => void vmStore.refresh(sessionId, true),
          }, t('action.refresh'))))

      let body
      if (data === null && snap.error) {
        body = h('div', { className: 'dsvmb_svEmpty', role: 'alert' },
          h('h3', { className: 'dsvmb_svEmptyTitle' }, t('error.title')),
          h('p', { className: 'dsvmb_svEmptyHint' }, snap.error),
          h('button', {
            type: 'button', className: 'dsvmb_btn dsvmb_btnBig',
            onClick: () => void vmStore.refresh(sessionId, true),
          }, t('action.retry')))
      } else if (data === null) {
        body = h('div', { className: 'dsvmb_empty' }, t('loading'))
      } else if (vms.length === 0) {
        body = h('div', { className: 'dsvmb_svEmpty' },
          h('span', { className: 'dsvmb_svEmptyMark' }, h(VmMark, { size: 36 })),
          h('h3', { className: 'dsvmb_svEmptyTitle' }, t('view.empty_title')),
          h('p', { className: 'dsvmb_svEmptyHint' }, t('view.empty_hint')))
      } else {
        body = h('div', { className: 'dsvmb_svBody' },
          h('aside', { className: 'dsvmb_svRail', 'aria-label': t('view.machines') },
            h('div', { className: 'dsvmb_svRailHead' },
              h('span', null, t('view.machines')),
              h('span', { className: 'dsvmb_svCount' }, String(vms.length))),
            vms.map(vm => h('button', {
              key: vm.id, type: 'button',
              className: 'dsvmb_svItem',
              'data-selected': selected?.id === vm.id,
              'aria-pressed': selected?.id === vm.id,
              onClick: () => { if (typeof vmStore.selectVm === 'function') vmStore.selectVm(sessionId, vm.id) },
            },
            h(StateDot, { state: vm.state }),
            h('span', { className: 'dsvmb_svItemBody' },
              h('span', { className: 'dsvmb_svItemName', title: vm.name }, vm.name),
              h('span', { className: 'dsvmb_svItemMeta' },
                `${stateLabel(t, vm.state)} · ${backendName(vm.backend, backends, t)}`))))),
          selected ? h('main', { className: 'dsvmb_svStage' },
            h('div', { className: 'dsvmb_svStageHead' },
              h('div', null,
                h('div', { className: 'dsvmb_svName' }, selected.name),
                h('div', { className: 'dsvmb_svMeta' },
                  h(StateDot, { state: selected.state }),
                  h('span', null, stateLabel(t, selected.state)),
                  h('span', { className: 'dsvmb_badge', 'data-kind': selected.disposition },
                    selected.disposition === 'sandbox' ? t('label.sandbox') : t('label.persistent')),
                  h('span', { className: 'dsvmb_badge', title: t('right.backend_note') },
                    backendName(selected.backend, backends, t)),
                  selected.disposition === 'sandbox'
                    ? h('span', { className: 'dsvmb_svCountdown' },
                        t('label.remaining_inline'),
                        h('span', { className: 'dsvmb_num' },
                          selectedExpired ? '---' : formatSeconds(
                            typeof selected.remaining_seconds === 'number'
                              ? selected.remaining_seconds - (Date.now() - now) / 1000
                              : undefined,
                          )))
                    : h('span', { className: 'dsvmb_svCountdown' }, t('label.no_expiry'))),
                h('span', { className: 'dsvmb_mono dsvmb_svId' }, selected.id))),
            h(VmScreen, {
              vm: selected, t, backends, now,
              pointerFeedback: pointer,
              nonce: captureTick || snap.receivedAt || 0,
              interactive: true, busy: busy !== '',
              onInput: input => void act(selected, 'input', { input }),
            }),
            h('div', { className: 'dsvmb_svControls' }, actionButtons),
            inputAvailable
              ? h(React.Fragment, null,
                  runningOrPaused(selected)
                    ? h('div', { className: 'dsvmb_svHint' },
                        caps.input === 'full' ? t('screen.click_hint') : t('screen.keyboard_only'))
                    : null,
                  h('div', { className: 'dsvmb_svInputRow' },
                    h('label', { className: 'dsvmb_svInputLabel', htmlFor: 'dsvmb-session-input' },
                      t('view.input_label')),
                    h('form', {
                      className: 'dsvmb_svInputForm',
                      onSubmit: event => {
                        event.preventDefault()
                        void sendText()
                      },
                    },
                    h('input', {
                      id: 'dsvmb-session-input',
                      className: 'dsvmb_svInput',
                      type: 'text',
                      value: inputText,
                      placeholder: t('view.input_placeholder'),
                      autoComplete: 'off',
                      spellCheck: false,
                      disabled: selected.state !== 'running' || busy !== '',
                      onChange: event => setInputText(event.target.value),
                    }),
                    h('button', {
                      type: 'submit',
                      className: 'dsvmb_btn dsvmb_btnBig',
                      disabled: selected.state !== 'running' || busy !== '' || inputText === '',
                    }, t('view.input_send'))),
                    h('div', { className: 'dsvmb_svKeys' },
                      [['enter', t('view.key_enter')], ['esc', t('view.key_esc')], ['tab', t('view.key_tab')]]
                        .map(([key, label]) => h('button', {
                          key, type: 'button', className: 'dsvmb_btn',
                          disabled: selected.state !== 'running' || busy !== '',
                          onClick: () => void act(selected, 'input', { input: { key } }),
                        }, label)))))
              : h('div', { className: 'dsvmb_svHint' }, t('screen.input_unavailable')))
            : null)
      }

      return h('section', { className: 'dsvmb_svRoot' },
        header,
        actionError !== null
          ? h('div', { className: 'dsvmb_error', role: 'alert' }, `${t('error.title')}: ${actionError}`)
          : null,
        snap.error && data !== null
          ? h('div', { className: 'dsvmb_error', role: 'alert' }, `${t('error.title')}: ${snap.error}`)
          : null,
        data?.backend?.available === false
          ? h('div', { className: 'dsvmb_warn' },
              h('span', { className: 'dsvmb_mono' }, data.backend.id ?? '---'),
              ' — ',
              data.backend.reason ?? t('label.available'))
          : null,
        body)
    }

    function runningOrPaused(vm) {
      return vm?.state === 'running' || vm?.state === 'paused'
    }

    function SessionVmView(props) {
      const snapshot = useSessionVm(props.vmStore, props.sessionId)
      return h(SessionVmDashboard, { ...props, snapshot })
    }

    function VmSidebarPanel({ t, sessionId, vmStore, snapshot }) {
      const snap = snapshot ?? EMPTY_SESSION_SNAPSHOT
      const data = snap.data
      const backends = Array.isArray(data?.backends) ? data.backends : []
      const vms = sessionMachines(data, sessionId)
      const pointerList = Array.isArray(data?.pointer_feedback) ? data.pointer_feedback.filter(Boolean) : []
      const runningCount = vms.filter(vm => vm.state === 'running').length
      const fallbackVm = vms.find(vm => runningOrPaused(vm)) ?? vms[0] ?? null
      const [busy, setBusy] = useState('')
      const [error, setError] = useState(null)
      const [backendBusy, setBackendBusy] = useState(false)
      const now = useNow(1000)
      const selected = vms.find(vm => vm.id === snap.selectedVmId) ?? fallbackVm
      const pointer = selected
        ? pointerList.find(item => item?.vm_id === selected.id) ?? null
        : null

      const act = async (vm, action, extra) => {
        if (!vm || busy !== '') return
        setBusy(`${vm.id}:${action}`)
        setError(null)
        try {
          await submitVmAction(vmStore, sessionId, vm, action, extra)
        } catch (failure) {
          setError(String(failure?.message ?? failure))
        } finally {
          setBusy('')
        }
      }
      const pickBackend = async value => {
        if (backendBusy || typeof value !== 'string' || value === '') return
        setBackendBusy(true)
        setError(null)
        try {
          await postBackendUse({ session: sessionId, backend: value })
          await vmStore.refresh(sessionId, true)
        } catch (failure) {
          setError(String(failure?.message ?? failure))
        } finally {
          setBackendBusy(false)
        }
      }
      const followGlobal = async () => {
        if (backendBusy) return
        setBackendBusy(true)
        setError(null)
        try {
          await postBackendUse({ session: sessionId, clear: true })
          await vmStore.refresh(sessionId, true)
        } catch (failure) {
          setError(String(failure?.message ?? failure))
        } finally {
          setBackendBusy(false)
        }
      }

      const quickActions = []
      if (selected) {
        if (selected.state === 'running') {
          quickActions.push(h('button', {
            key: 'pause', type: 'button', className: 'dsvmb_btn', disabled: busy !== '',
            title: t('action.pause_hint'),
            onClick: () => void act(selected, 'pause'),
          }, t('action.pause')))
          quickActions.push(h('button', {
            key: 'stop', type: 'button', className: 'dsvmb_btn', disabled: busy !== '',
            title: t('action.stop_hint'),
            onClick: () => void act(selected, 'stop'),
          }, t('action.stop')))
          quickActions.push(h('button', {
            key: 'shutdown', type: 'button', className: 'dsvmb_btn', disabled: busy !== '',
            title: t('action.shutdown_hint'),
            onClick: () => void act(selected, 'shutdown'),
          }, t('action.shutdown')))
        } else if (selected.state === 'paused' || selected.state === 'saved') {
          quickActions.push(h('button', {
            key: 'resume', type: 'button', className: 'dsvmb_btn',
            disabled: busy !== '' || selected.expired === true,
            onClick: () => void act(selected, 'resume'),
          }, t('action.resume')))
          quickActions.push(h('button', {
            key: 'stop', type: 'button', className: 'dsvmb_btn', disabled: busy !== '',
            title: t('action.stop_hint'),
            onClick: () => void act(selected, 'stop'),
          }, t('action.stop')))
        } else {
          quickActions.push(h('button', {
            key: 'start', type: 'button', className: 'dsvmb_btn',
            disabled: busy !== '' || selected.expired === true,
            onClick: () => void act(selected, 'start'),
          }, t('action.start')))
        }
      }

      const header = h('header', { className: 'dsvmb_sideHead' },
        h('div', { className: 'dsvmb_sideHeading' },
          h(VmMark, { size: 18 }),
          h('h2', { className: 'dsvmb_sideTitle' }, t('right.title'))),
        h('button', {
          type: 'button', className: 'dsvmb_btn', disabled: snap.loading,
          onClick: () => void vmStore.refresh(sessionId, true),
        }, t('action.refresh')))
      if (data === null) {
        return h('section', { className: 'dsvmb_side' },
          header,
          error !== null
            ? h('div', { className: 'dsvmb_error', role: 'alert' }, `${t('error.title')}: ${error}`)
            : null,
          snap.error
            ? h(React.Fragment, null,
                h('div', { className: 'dsvmb_error', role: 'alert' }, `${t('error.title')}: ${snap.error}`),
                h('div', { className: 'dsvmb_sideEmpty' },
                  h('button', {
                    type: 'button', className: 'dsvmb_btn',
                    onClick: () => void vmStore.refresh(sessionId, true),
                  }, t('action.retry'))))
            : h('div', { className: 'dsvmb_sideEmpty' }, t('loading')))
      }
      return h('section', { className: 'dsvmb_side' },
        header,
        error !== null
          ? h('div', { className: 'dsvmb_error', role: 'alert' }, `${t('error.title')}: ${error}`)
          : null,
        snap.error
          ? h('div', { className: 'dsvmb_error', role: 'alert' }, `${t('error.title')}: ${snap.error}`)
          : null,
        h('div', { className: 'dsvmb_sideField' },
          h('span', { className: 'dsvmb_sideLabel' }, t('right.backend')),
          h('div', { className: 'dsvmb_sideBackendRow' },
            h('select', {
              className: 'dsvmb_select',
              'aria-label': t('right.backend'),
              value: data?.backend?.id ?? '',
              disabled: backendBusy || backends.length === 0,
              onChange: event => void pickBackend(event.target.value),
            }, backends.map(entry => h('option', { key: entry.id, value: entry.id },
              backendName(entry, backends, t)))),
            data?.backend_source ? h('span', { className: 'dsvmb_srcBadge' },
              backendSourceLabel(data.backend_source, t)) : null),
          data?.backend_source === 'session'
            ? h('button', {
                type: 'button', className: 'dsvmb_btn',
                disabled: backendBusy,
                onClick: () => void followGlobal(),
              }, t('backend.follow_global'))
            : null,
          h('span', { className: 'dsvmb_svHint' }, t('right.backend_note'))),
        h('div', { className: 'dsvmb_sideStats' },
          h('div', { className: 'dsvmb_stat' },
            h('span', { className: 'dsvmb_statValue' }, String(vms.length)),
            h('span', { className: 'dsvmb_statLabel' }, t('right.total'))),
          h('div', { className: 'dsvmb_stat' },
            h('span', { className: 'dsvmb_statValue' }, String(runningCount)),
            h('span', { className: 'dsvmb_statLabel' }, t('right.running')))),
        vms.length === 0
          ? h('div', { className: 'dsvmb_sideEmpty' }, t('right.empty'))
          : h(React.Fragment, null,
              h('div', { className: 'dsvmb_sideVmList', role: 'group', 'aria-label': t('right.machines') },
                vms.map(vm => h('button', {
                  key: vm.id, type: 'button', className: 'dsvmb_sideVm',
                  'data-selected': selected?.id === vm.id,
                  'aria-pressed': selected?.id === vm.id,
                  title: vm.name,
                  onClick: () => { if (typeof vmStore.selectVm === 'function') vmStore.selectVm(sessionId, vm.id) },
                }, h(StateDot, { state: vm.state }), h('span', { className: 'dsvmb_sideVmName' }, vm.name)))),
              selected
                ? h('div', { className: 'dsvmb_sidePreview' },
                    h('div', { className: 'dsvmb_sidePreviewHead' },
                      h('span', { className: 'dsvmb_sideVmTitle', title: selected.name }, selected.name),
                      h('span', { className: 'dsvmb_svMeta' },
                        h(StateDot, { state: selected.state }),
                        h('span', null, stateLabel(t, selected.state)))),
                    h(VmScreen, {
                      vm: selected, t, backends, now,
                      pointerFeedback: pointer,
                      nonce: snap.receivedAt || 0,
                    }),
                    h('div', { className: 'dsvmb_svMeta' },
                      h('span', { className: 'dsvmb_badge', 'data-kind': selected.disposition },
                        selected.disposition === 'sandbox' ? t('label.sandbox') : t('label.persistent')),
                      h('span', { className: 'dsvmb_badge', title: t('right.backend_note') },
                        backendName(selected.backend, backends, t)),
                      selected.disposition === 'sandbox'
                        ? h('span', { className: 'dsvmb_svCountdown' },
                            t('label.remaining_inline'),
                            h('span', { className: 'dsvmb_num' },
                              selected.expired === true ? '---' : formatSeconds(
                                typeof selected.remaining_seconds === 'number'
                                  ? selected.remaining_seconds - (Date.now() - now) / 1000
                                  : undefined,
                              )))
                        : null),
                    h('div', { className: 'dsvmb_rowActions' }, quickActions))
                : null))
    }

    function VmSidebarTab(props) {
      const snapshot = useSessionVm(props.vmStore, props.sessionId)
      return h(VmSidebarPanel, { ...props, snapshot })
    }

    function VmHeaderButton({ t, sessionId, vmStore, onOpen }) {
      const snapshot = useSessionVm(vmStore, sessionId)
      const vms = sessionMachines(snapshot.data, sessionId)
      const running = vms.filter(vm => vm.state === 'running').length
      const loaded = snapshot.data !== null
      const failed = Boolean(snapshot.error)
      const title = failed
        ? `${t('header.open')} · ${loaded ? `${running}/${vms.length} · ` : ''}${t('error.title')}: ${snapshot.error}`
        : loaded
          ? `${t('header.open')} · ${running}/${vms.length}`
          : t('header.open')
      return h('button', {
        type: 'button',
        className: 'dsvmb_hdrBtn',
        'data-active': running > 0 && !failed,
        'data-error': failed ? 'true' : undefined,
        title,
        'aria-label': title,
        onClick: () => { if (typeof onOpen === 'function') onOpen() },
      },
      h('span', { className: 'dsvmb_hdrIcon' }, h(VmMark, { size: 15 })),
      h('span', { className: 'dsvmb_hdrBadge' }, failed ? '!' : loaded ? `${running}/${vms.length}` : '…'))
    }

    function VmEnvRow({ t, sessionId, vmStore, kind, onOpen, dismissOverlay }) {
      const snapshot = useSessionVm(vmStore, sessionId)
      const data = snapshot.data
      const vms = sessionMachines(data, sessionId)
      const running = vms.filter(vm => vm.state === 'running').length
      const failed = Boolean(snapshot.error)
      let label = ''
      let value = '…'
      let title = ''
      if (kind === 'machines') {
        label = t('env.machines')
        value = data === null ? '…' : String(vms.length)
        title = `${label} · ${vms.length}`
      } else if (kind === 'running') {
        label = t('env.running')
        value = data === null ? '…' : String(running)
        title = `${label} · ${running}/${vms.length}`
      } else {
        label = t('env.backend')
        value = data?.backend ? backendName(data.backend, data.backends, t) : '…'
        title = data?.backend
          ? `${label} · ${value} · ${backendSourceLabel(data.backend_source, t)}`
          : label
      }
      if (failed) {
        value = '!'
        title = `${label} · ${t('error.title')}: ${snapshot.error}`
      } else {
        title = `${title} · ${t('env.open_hint')}`
      }
      return h('div', {
        'data-session-panel-row': '',
        'data-vm-bridge-row': kind,
      },
      h('button', {
        type: 'button',
        'data-row-part': 'body',
        title,
        onClick: () => {
          if (typeof dismissOverlay === 'function') dismissOverlay()
          if (typeof onOpen === 'function') onOpen()
        },
      },
      h('span', { 'data-row-part': 'icon', 'aria-hidden': 'true' }, h(VmMark, { size: 16 })),
      h('span', { 'data-row-part': 'content' }, label)),
      h('span', {
        'data-row-part': 'trailing',
        className: 'dsvmb_envValue',
        'data-error': failed ? 'true' : undefined,
      }, value))
    }

    function SidebarEntry() {
      return h(VmMark, { size: 18 })
    }

    return {
      inject: ['slots', 'locale', 'layout'],
      // Exposed for the render test: the components must render standalone with
      // plain props, without the slot machinery.
      __internals: {
        VmsPanel,
        VmCard,
        VmTable,
        PresetTable,
        BackendTab,
        GrantsTab,
        AuditTab,
        VmMark,
        VmScreen,
        SessionVmView,
        SessionVmDashboard,
        VmSidebarPanel,
        VmSidebarTab,
        VmHeaderButton,
        VmEnvRow,
        pointerOverlayPosition,
        guestPointFromPointer,
        vmCapabilities,
        sessionMachines,
        backendName,
        backendSourceLabel,
        createVmStore,
        capabilityValueText,
        backendCapabilitySummary,
        formatSeconds,
        formatBytes,
        TABS,
        PANEL_ID,
        SESSION_VIEW_ID,
        RIGHT_TAB_KIND,
        RIGHT_TAB_ID,
        ENV_ROW_IDS,
        dictionaries: { zh, en },
      },
      apply(ctx) {
        ctx.effect(() => ctx.locale.register(NS, { zh, en }), 'vm-bridge client: dictionaries')
        installStyles(ctx)

        const t = ctx.locale.bind(NS)
        const vmStore = createVmStore()

        ctx.effect(() => ctx.slots.inject('main', () => ctx.slots.register({
          name: 'main',
          key: PANEL_ID,
          locale: NS,
          inject: () => ({ t }),
        }, VmsPanel)), 'vm-bridge client: main panel')

        ctx.effect(() => ctx.slots.inject('sidebar.panellist', () => ctx.slots.register({
          name: 'sidebar.panellist',
          id: PANEL_ID,
          order: 15,
          locale: NS,
          label: () => t('panel.title'),
        }, SidebarEntry)), 'vm-bridge client: sidebar entry')

        // Top conversation View: one full-size, per-Session VM console.
        ctx.effect(() => ctx.slots.inject('conversation.view', () => ctx.slots.register({
          name: 'conversation.view',
          id: SESSION_VIEW_ID,
          order: 20,
          locale: NS,
          label: () => t('view.tab'),
          inject: () => ({ t, vmStore }),
        }, SessionVmView)), 'vm-bridge client: session view')

        // Right Sidebar tab and the compact entries around the conversation.
        // These services are optional in the client frame and are reached
        // through ctx.inject so the rest of the plugin still activates without
        // them.
        if (typeof ctx.inject === 'function') {
          ctx.inject(['sidebarRightTabs', 'sidebarRight'], scope => {
            const openVmTab = () => {
              try {
                scope.sidebarRight.openTab(RIGHT_TAB_KIND)
              } catch {
                // A closed or unavailable right Sidebar must not break the page.
              }
            }

            scope.effect(() => scope.sidebarRightTabs.register({
              id: RIGHT_TAB_ID,
              kind: RIGHT_TAB_KIND,
              priority: 'extension',
              title: () => t('right.title'),
              guide: [{
                id: RIGHT_TAB_KIND,
                order: 80,
                title: () => t('right.title'),
                description: () => t('right.description'),
                icon: VmMark,
              }],
            }), 'vm-bridge client: right tab type')

            scope.effect(() => scope.slots.inject('sidebar.right.pane.tab', () => scope.slots.register({
              name: 'sidebar.right.pane.tab',
              key: RIGHT_TAB_ID,
              locale: NS,
              inject: () => ({ t, vmStore }),
            }, VmSidebarTab)), 'vm-bridge client: right status tab')

            scope.effect(() => scope.slots.inject('conversation.session.header.utilities', () =>
              scope.slots.register({
                name: 'conversation.session.header.utilities',
                id: 'vm-bridge-open',
                order: 33,
                locale: NS,
                label: () => t('header.open'),
                inject: () => ({ t, vmStore, onOpen: openVmTab }),
              }, VmHeaderButton)), 'vm-bridge client: header status button')

            const envRows = [
              ['machines', ENV_ROW_IDS.machines, 50],
              ['running', ENV_ROW_IDS.running, 51],
              ['backend', ENV_ROW_IDS.backend, 52],
            ]
            for (const [kind, id, order] of envRows) {
              scope.effect(() => scope.slots.inject('conversation.session.panel.environment.row', () =>
                scope.slots.register({
                  name: 'conversation.session.panel.environment.row',
                  id,
                  order,
                  locale: NS,
                  inject: () => ({ t, vmStore, kind, onOpen: openVmTab }),
                }, VmEnvRow)), `vm-bridge client: environment row ${kind}`)
            }
          })
        }

        // Read-only diagnostic provider: its presence proves the Client half
        // activated, and it reports what this plugin registered. It never changes
        // runtime state.
        ctx.inject(['cordisInspect'], scope => {
          scope.effect(() => scope.cordisInspect.register({
            manifest: {
              id: 'VmBridge',
              description:
                'Virtual-machine UI status: the sidebar/main/right/conversation seats, environment '
                + 'rows, active per-session backend summary and Host routes used by the plugin.',
              methods: [
                {
                  name: 'status',
                  description: 'Report the registered panel, tabs, sidebar seat and routes.',
                  inputSchema: { type: 'object', properties: {}, additionalProperties: false },
                  outputSchema: { description: 'Panel registration and client activation state.' },
                },
              ],
            },
            query(method) {
              if (method !== 'status') throw new Error(`VmBridge: unknown method ${method}`)
              // Report the live seats, not just what this plugin asked for: an
              // entry that was registered but collapsed would show here as absent.
              const seats = (slotName) => {
                try {
                  const slots = ctx.get('slots')
                  const entries = slots?.entries?.(slotName)
                  if (!Array.isArray(entries)) return null
                  return entries.map(entry => {
                    const record = entry?.registration ?? entry?.options ?? entry ?? {}
                    return {
                      name: record.name ?? null,
                      key: record.key ?? null,
                      id: record.id ?? null,
                      order: record.order ?? null,
                      fields: entry !== null && typeof entry === 'object' ? Object.keys(entry) : null,
                    }
                  })
                } catch {
                  return null
                }
              }
              const mainSeats = seats('main')
              const sidebarSeats = seats('sidebar.panellist')
              const viewSeats = seats('conversation.view')
              const environmentSeats = seats('conversation.session.panel.environment.row')
              const rightTabSeats = seats('sidebar.right.pane.tab')
              const utilitySeats = seats('conversation.session.header.utilities')
              const seated = (list, field, value) =>
                list === null ? null : list.some(entry => entry[field] === value)
              return {
                active: true,
                panelKey: PANEL_ID,
                sidebarId: PANEL_ID,
                sidebarOrder: 15,
                tabs: TABS.slice(),
                routes: [
                  '/vm-bridge/state',
                  '/vm-bridge/screenshot',
                  '/vm-bridge/screenshot/stream',
                  '/vm-bridge/action',
                  '/vm-bridge/backend/setup',
                  '/vm-bridge/backend/use',
                ],
                conversationViewId: SESSION_VIEW_ID,
                rightTabId: RIGHT_TAB_ID,
                rightTabKind: RIGHT_TAB_KIND,
                environmentRowIds: Object.values(ENV_ROW_IDS),
                localeNamespace: NS,
                seats: {
                  main: mainSeats,
                  mainSeated: seated(mainSeats, 'key', PANEL_ID) ?? seated(mainSeats, 'id', PANEL_ID),
                  sidebar: sidebarSeats,
                  sidebarSeated:
                    seated(sidebarSeats, 'id', PANEL_ID) ?? seated(sidebarSeats, 'key', PANEL_ID),
                  conversationView: viewSeats,
                  conversationViewSeated: seated(viewSeats, 'id', SESSION_VIEW_ID),
                  environmentRows: environmentSeats,
                  environmentRowsSeated: Object.values(ENV_ROW_IDS).every(id => seated(environmentSeats, 'id', id)),
                  rightTab: rightTabSeats,
                  rightTabSeated: seated(rightTabSeats, 'key', RIGHT_TAB_ID),
                  headerUtilities: utilitySeats,
                  headerUtilitySeated: seated(utilitySeats, 'id', 'vm-bridge-open'),
                },
              }
            },
          }), 'vm-bridge client: inspect provider')
        })
      },
    }
  },
})
