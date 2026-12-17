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
    const { useCallback, useEffect, useMemo, useRef, useState } = React

    const NS = 'vmBridge'
    const PANEL_ID = 'vm-bridge'
    const POLL_MS = 5000
    const TABS = ['monitor', 'list', 'presets', 'backend', 'grants', 'audit']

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
@media (prefers-reduced-motion:reduce){.dsvmb_tab{transition:none}}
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
    async function readState(session) {
      const url = `/vm-bridge/state?session=${encodeURIComponent(session)}`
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
        pointerOverlayPosition,
        capabilityValueText,
        backendCapabilitySummary,
        formatSeconds,
        formatBytes,
        TABS,
        PANEL_ID,
        dictionaries: { zh, en },
      },
      apply(ctx) {
        ctx.effect(() => ctx.locale.register(NS, { zh, en }), 'vm-bridge client: dictionaries')
        installStyles(ctx)

        const t = ctx.locale.bind(NS)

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

        // Read-only diagnostic provider: its presence proves the Client half
        // activated, and it reports what this plugin registered. It never changes
        // runtime state.
        ctx.inject(['cordisInspect'], scope => {
          scope.effect(() => scope.cordisInspect.register({
            manifest: {
              id: 'VmBridge',
              description:
                'Virtual-machine panel status: the sidebar entry, the main panel key, the tab set '
                + 'and the Host routes this plugin uses.',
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
                ],
                localeNamespace: NS,
                seats: {
                  main: mainSeats,
                  mainSeated: seated(mainSeats, 'key', PANEL_ID) ?? seated(mainSeats, 'id', PANEL_ID),
                  sidebar: sidebarSeats,
                  sidebarSeated:
                    seated(sidebarSeats, 'id', PANEL_ID) ?? seated(sidebarSeats, 'key', PANEL_ID),
                },
              }
            },
          }), 'vm-bridge client: inspect provider')
        })
      },
    }
  },
})
