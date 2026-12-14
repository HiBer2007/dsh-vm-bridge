// @local/dsh-vm-bridge — Client half.
//
// One left-sidebar entry ("Virtual machines") and the main panel it opens. The
// panel is read-mostly: it renders the Host route `/vm-bridge/state` (which is
// cookie-gated) and posts UI actions to `/vm-bridge/action`. Every VM operation
// still runs in the kernel; this half never talks to a hypervisor.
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
      'panel.subtitle': '会话作用域的虚拟机、预设磁盘与后端',
      'tab.monitor': '监视',
      'tab.list': '虚拟机列表',
      'tab.presets': '预设磁盘',
      'tab.backend': '后端设置',
      'tab.grants': '授权管理',
      'tab.audit': '操作审计',
      'action.refresh': '刷新',
      'action.capture': '截图',
      'action.start': '启动',
      'action.stop': '停止',
      'action.shutdown': '关机',
      'action.delete': '删除',
      'state.off': '已停止',
      'state.running': '运行中',
      'state.paused': '已暂停',
      'state.saved': '已保存',
      'state.unknown': '未知',
      'label.sandbox': '沙箱',
      'label.persistent': '常规',
      'label.remaining': '剩余',
      'label.expired': '已过期',
      'label.no_expiry': '不弃用',
      'label.owner': '属主',
      'label.backend': '后端',
      'label.token': '令牌',
      'label.sandbox_only': '仅沙箱模式',
      'label.yes': '是',
      'label.no': '否',
      'label.size': '大小',
      'label.refs': '引用',
      'label.scope': '范围',
      'label.grantee': '受授会话',
      'label.until': '到期',
      'label.purpose': '简述',
      'label.operation': '操作',
      'label.session': '会话',
      'label.time': '时间',
      'label.capability': '能力',
      'label.required': '所需权限',
      'empty.vms': '这个工作区还没有虚拟机。让代理创建一台，或在会话里调用 `vm_create`。',
      'empty.presets': '还没有登记预设磁盘。用 `vmbridge preset import` 登记第一块只读镜像。',
      'empty.grants': '没有跨会话授权。',
      'empty.audit': '还没有操作记录。',
      'empty.monitor': '没有可监视的虚拟机。',
      'note.screenshot_unavailable': '该后端暂不支持画面',
      'error.title': '读取失败',
      'loading': '正在读取…',
      'note.backend_hint': '切换后端请在内核侧执行 `vmbridge setup --backend <id>`；此页只读展示当前状态。',
      'note.grants_hint': '会话之间默认互不可见；授权只能由属主会话执行 `vmbridge auth grant` 或在此页确认。',
    }

    const en = {
      'panel.title': 'Virtual machines',
      'panel.subtitle': 'Session-scoped VMs, preset disks and backends',
      'tab.monitor': 'Monitor',
      'tab.list': 'Virtual machines',
      'tab.presets': 'Preset disks',
      'tab.backend': 'Backend',
      'tab.grants': 'Grants',
      'tab.audit': 'Audit',
      'action.refresh': 'Refresh',
      'action.capture': 'Capture',
      'action.start': 'Start',
      'action.stop': 'Stop',
      'action.shutdown': 'Shut down',
      'action.delete': 'Delete',
      'state.off': 'Stopped',
      'state.running': 'Running',
      'state.paused': 'Paused',
      'state.saved': 'Saved',
      'state.unknown': 'Unknown',
      'label.sandbox': 'Sandbox',
      'label.persistent': 'Persistent',
      'label.remaining': 'Remaining',
      'label.expired': 'Expired',
      'label.no_expiry': 'No expiry',
      'label.owner': 'Owner',
      'label.backend': 'Backend',
      'label.token': 'Token',
      'label.sandbox_only': 'Sandbox only',
      'label.yes': 'yes',
      'label.no': 'no',
      'label.size': 'Size',
      'label.refs': 'Refs',
      'label.scope': 'Scope',
      'label.grantee': 'Grantee',
      'label.until': 'Until',
      'label.purpose': 'Purpose',
      'label.operation': 'Operation',
      'label.session': 'Session',
      'label.time': 'Time',
      'label.capability': 'Capability',
      'label.required': 'Required',
      'empty.vms': 'No virtual machines in this workspace yet. Ask the agent to create one, or call `vm_create`.',
      'empty.presets': 'No preset disks registered. Use `vmbridge preset import` for the first read-only image.',
      'empty.grants': 'No cross-session grants.',
      'empty.audit': 'No operations recorded yet.',
      'empty.monitor': 'Nothing to monitor.',
      'note.screenshot_unavailable': 'This backend cannot provide a screen yet',
      'error.title': 'Could not read state',
      'loading': 'Loading…',
      'note.backend_hint': 'Switch backends in the kernel with `vmbridge setup --backend <id>`; this page only reports the current state.',
      'note.grants_hint': 'Sessions cannot see each other by default. Only the owning session can grant access, via `vmbridge auth grant` or this page.',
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
.dsvmb_thumb{aspect-ratio:4/3;background:var(--dsw-alias-bg-layer-2);display:flex;align-items:center;justify-content:center;overflow:hidden}
.dsvmb_thumb img{width:100%;height:100%;object-fit:contain;display:block}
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

    function screenshotUrl(vm, nonce) {
      const owner = encodeURIComponent(vm.owner_session ?? '')
      return `/vm-bridge/screenshot?vm=${encodeURIComponent(vm.id)}&session=${owner}&t=${nonce}`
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

    function VmCard({ vm, t, busy, now, nonce, onAct, onCapture }) {
      const remaining = typeof vm.remaining_seconds === 'number' ? vm.remaining_seconds - (Date.now() - now) / 1000 : undefined
      const expired = vm.expired === true || (typeof remaining === 'number' && remaining <= 0)
      const caps = vm.backend_capabilities ?? {}
      const canCapture = caps.screenshot !== undefined && caps.screenshot !== 'none'
      return h('article', { className: 'dsvmb_card' },
        h('div', { className: 'dsvmb_thumb' },
          canCapture
            ? h('img', { src: screenshotUrl(vm, nonce), alt: vm.name, loading: 'lazy' })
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
                  `${t('label.remaining')}：`,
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
            h('th', null, 'ID'),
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
            h('th', null, 'ID'),
            h('th', null, '标题'),
            h('th', null, 'OS'),
            h('th', null, t('label.size')),
            h('th', null, t('label.refs')),
            h('th', null, '标签'))),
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

    function BackendTab({ data, t }) {
      const backend = data.backend ?? {}
      const caps = backend.capabilities ?? {}
      const required = backend.required_privilege ?? {}
      const rows = [
        ['create', caps.create],
        ['configure', caps.configure],
        ['snapshot', caps.snapshot],
        ['remote connect', caps.remote_connect],
        ['screen', caps.screenshot],
        ['input', caps.input],
        ['preset clone', caps.sandbox_disks],
      ]
      return h('div', null,
        h('dl', { className: 'dsvmb_kv' },
          h('dt', null, t('label.backend')),
          h('dd', null,
            `${backend.display_name ?? backend.id ?? '---'}`,
            backend.implemented === false ? ' （未实现）' : '',
            backend.available === false ? ` — ${backend.reason ?? '不可用'}` : ''),
          h('dt', null, t('label.token')),
          h('dd', null, data.token?.level ?? '---'),
          h('dt', null, t('label.sandbox_only')),
          h('dd', null, data.sandbox_only ? t('label.yes') : t('label.no'))),
        h('div', { className: 'dsvmb_sectionTitle' }, t('label.capability')),
        h('div', { className: 'dsvmb_caps' }, rows.map(([name, value]) => h('span', {
          key: name,
          className: 'dsvmb_badge',
          title: `${name}: ${value}`,
        },
          h('span', { className: 'dsvmb_mono' }, name),
          h('span', null, ': '),
          h('span', { className: 'dsvmb_mono' }, value === undefined ? '---' : String(value))))),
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
        Array.isArray(data.backends) && data.backends.length > 0
          ? h('div', null,
              h('div', { className: 'dsvmb_sectionTitle' }, '后端清单'),
              h('table', { className: 'dsvmb_table' },
                h('thead', null,
                  h('tr', null,
                    h('th', null, 'ID'),
                    h('th', null, '名称'),
                    h('th', null, '可用'),
                    h('th', null, '已实现'),
                    h('th', null, '模式'))),
                h('tbody', null, data.backends.map(entry => h('tr', { key: entry.id },
                  h('td', { className: 'dsvmb_mono' }, entry.id),
                  h('td', null, entry.display_name ?? '---'),
                  h('td', null, entry.available ? t('label.yes') : t('label.no')),
                  h('td', null, entry.implemented ? t('label.yes') : t('label.no')),
                  h('td', null, (entry.modes ?? []).join(', ') || '---'))))))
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
            h('td', { className: 'dsvmb_mono' }, grant.vm_id ?? 'all'),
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
            h('th', null, 'VM'))),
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
      const presets = Array.isArray(data?.presets) ? data.presets : []
      const grants = Array.isArray(data?.grants) ? data.grants : []
      const records = Array.isArray(data?.audit) ? data.audit : []

      const body = useMemo(() => {
        if (loading) return h(Empty, { text: t('loading') })
        if (tab === 'monitor') {
          return vms.length === 0
            ? h(Empty, { text: t('empty.monitor') })
            : h('div', { className: 'dsvmb_grid' },
                vms.map(vm => h(VmCard, {
                  key: vm.id,
                  vm,
                  t,
                  busy,
                  now,
                  nonce,
                  onAct: act,
                  onCapture: capture,
                })))
        }
        if (tab === 'list') return h(VmTable, { vms, t, busy, now, onAct: act })
        if (tab === 'presets') return h(PresetTable, { presets, t })
        if (tab === 'backend') return h(BackendTab, { data: data ?? {}, t })
        if (tab === 'grants') return h(GrantsTab, { grants, t })
        return h(AuditTab, { records, t })
      }, [tab, vms, presets, grants, records, data, loading, busy, now, nonce, t, act, capture])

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
        formatSeconds,
        formatBytes,
        TABS,
        PANEL_ID,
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
                routes: ['/vm-bridge/state', '/vm-bridge/screenshot', '/vm-bridge/action'],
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
