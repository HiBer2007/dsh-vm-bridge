// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// Render tests for the Client half. The panel components are exercised with plain
// props through react-dom/server, so a broken component fails here instead of
// blanking a slot in the running page.
//
// Run: node --test test/render.test.mjs   (needs react + react-dom: npm install)

import { test } from 'node:test'
import assert from 'node:assert/strict'
import React from 'react'
import { renderToStaticMarkup } from 'react-dom/server'

// The client bundle registers itself through window.__ModuleLoader__; capture the
// factory instead of letting it look for a browser.
let spec
globalThis.window = {
  __ModuleLoader__: {
    load(candidate) {
      spec = candidate
    },
  },
}

await import('../client.js')

assert.ok(spec, 'client.js must register a module factory')
assert.equal(spec.id, '@local/dsh-vm-bridge')

const client = spec.factory(name => {
  if (name === 'react') return React
  throw new Error(`unexpected require(${name})`)
})

const {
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
  dictionaries,
} = client.__internals

const t = key => key
const zhT = key => dictionaries.zh[key] ?? key

const now = Date.now()

function sandboxVm(overrides = {}) {
  return {
    id: 'aabbccddeeff',
    name: 'sandbox-demo',
    backend: 'mock',
    state: 'running',
    disposition: 'sandbox',
    owner_session: 'session-a',
    preset_id: 'tools:base',
    expire_at: '2026-12-14T20:00:00Z',
    remaining_seconds: 3600,
    expired: false,
    tags: [],
    config: { cpu: 2 },
    created_at: '2026-12-14T10:00:00Z',
    updated_at: '2026-12-14T10:00:00Z',
    last_purpose: 'run the tests',
    backend_capabilities: { screenshot: 'full', input: 'full', create: true },
    ...overrides,
  }
}

function sessionData(overrides = {}) {
  const backendMock = {
    id: 'mock',
    display_name: 'Mock (test only)',
    available: true,
    implemented: true,
    active: true,
    capabilities: { create: true, screenshot: 'full', input: 'full', sandbox_disks: true },
  }
  const backendHyperv = {
    id: 'hyperv',
    display_name: 'Hyper-V',
    available: false,
    implemented: true,
    active: false,
    capabilities: { create: true, screenshot: 'full', input: 'full', sandbox_disks: true },
  }
  const mine = sandboxVm({ owner_session: 'session-a' })
  const other = sandboxVm({ id: 'bbbbccccdddd', name: 'other-vm', owner_session: 'session-b' })
  return {
    session: 'session-a',
    backend: backendMock,
    backend_source: 'global',
    global_backend: 'mock',
    session_backend: null,
    sandbox_only: false,
    token: { level: 'admin' },
    vm_counts: { owned: 1, owned_sandbox: 1, owned_persistent: 0 },
    vms: [mine, other],
    session_vms: [mine],
    pointer_feedback: [],
    backends: [backendHyperv, backendMock],
    presets: [],
    grants: [],
    audit: [],
    ...overrides,
  }
}

function snapshotFor(data, overrides = {}) {
  return { loading: false, data, error: null, receivedAt: 1700000000000, ...overrides }
}

function storeWithSnapshot(snapshot) {
  return {
    refresh: async () => snapshot,
    subscribe: () => () => {},
    getSnapshot: () => snapshot,
  }
}

test('the module registers the panel contract', () => {
  assert.deepEqual(client.inject, ['slots', 'locale', 'layout'])
  assert.equal(PANEL_ID, 'vm-bridge')
  assert.deepEqual(TABS, ['monitor', 'list', 'presets', 'backend', 'grants', 'audit'])
  assert.equal(typeof client.apply, 'function')
  assert.equal(typeof client.__internals.VmsPanel, 'function')
})

test('virtual pointer coordinates follow the letterboxed thumbnail', () => {
  const image = { width: 1920, height: 1080 }
  assert.deepEqual(pointerOverlayPosition({ x: 960, y: 540 }, image), { left: 50, top: 50 })
  const topLeft = pointerOverlayPosition({ x: 0, y: 0 }, image)
  assert.equal(topLeft.left, 0)
  assert.equal(topLeft.top, 12.5)
  assert.equal(pointerOverlayPosition({ x: 1920, y: 0 }, image), null)
  assert.equal(pointerOverlayPosition({ x: 1, y: 1 }, { width: 0, height: 0 }), null)
  const tall = pointerOverlayPosition({ x: 0, y: 0 }, { width: 600, height: 900 })
  assert.equal(tall.left, 25)
  assert.equal(tall.top, 0)
})

test('capability badges and summaries read as plain language', () => {
  const identity = key => key
  const caps = { create: true, screenshot: 'full', sandbox_disks: false }
  const summary = backendCapabilitySummary(caps, identity)
  assert.match(summary, /cap\.create=label\.yes/)
  assert.match(summary, /cap\.screen=full/)
  assert.match(summary, /cap\.preset_clone=label\.no/)
  assert.equal(capabilityValueText(undefined, identity), '---')
  assert.equal(backendCapabilitySummary(null, identity), '---')
})

test('the mark renders as a themed svg', () => {
  const markup = renderToStaticMarkup(React.createElement(VmMark, { size: 20 }))
  assert.match(markup, /^<svg/)
  assert.match(markup, /viewBox="0 0 36 36"/)
  assert.match(markup, /currentColor/)
  assert.match(markup, /width="20"/)
})

test('a sandbox card shows its countdown and states', () => {
  const markup = renderToStaticMarkup(
    React.createElement(VmCard, {
      vm: sandboxVm(),
      t,
      busy: '',
      now,
      nonce: 1,
      onAct: () => {},
      onCapture: () => {},
    }),
  )
  assert.match(markup, /sandbox-demo/)
  assert.match(markup, /data-state="running"/)
  assert.match(markup, /label\.sandbox/)
  assert.match(markup, /dsvmb_num/) // fixed-width countdown slot
  assert.match(markup, /\/vm-bridge\/screenshot/)
  assert.match(markup, /aabbccddeeff/)
})

test('an expired sandbox shows a placeholder, not a stale countdown', () => {
  const markup = renderToStaticMarkup(
    React.createElement(VmCard, {
      vm: sandboxVm({ expired: true, remaining_seconds: -10 }),
      t,
      busy: '',
      now,
      nonce: 1,
      onAct: () => {},
      onCapture: () => {},
    }),
  )
  assert.match(markup, /---/)
  assert.match(markup, /disabled/)
})

test('a backend without a screen says so instead of showing an image', () => {
  const markup = renderToStaticMarkup(
    React.createElement(VmCard, {
      vm: sandboxVm({ backend_capabilities: { screenshot: 'none', input: 'none' } }),
      t,
      busy: '',
      now,
      nonce: 1,
      onAct: () => {},
      onCapture: () => {},
    }),
  )
  assert.match(markup, /note\.screenshot_unavailable/)
  assert.doesNotMatch(markup, /<img/)
})

test('a VM without explicit capabilities falls back to the backend catalog', () => {
  // `vm list` omits backend_capabilities; the live state response carries them
  // under `backends` instead. The card must still offer capture and render an
  // image for a screen-capable backend.
  const markup = renderToStaticMarkup(
    React.createElement(VmCard, {
      vm: sandboxVm({ backend_capabilities: undefined }),
      backends: [{ id: 'mock', capabilities: { screenshot: 'full', input: 'full' } }],
      t,
      busy: '',
      now,
      nonce: 1,
      onAct: () => {},
      onCapture: () => {},
    }),
  )
  assert.match(markup, /<img/)
  assert.match(markup, /\/vm-bridge\/screenshot/)
  assert.match(markup, /action\.capture/)
  assert.doesNotMatch(markup, /note\.screenshot_unavailable/)
})

test('a persistent VM has no expiry label', () => {
  const markup = renderToStaticMarkup(
    React.createElement(VmCard, {
      vm: sandboxVm({ disposition: 'persistent', remaining_seconds: null, expire_at: null }),
      t,
      busy: '',
      now,
      nonce: 1,
      onAct: () => {},
      onCapture: () => {},
    }),
  )
  assert.match(markup, /label\.no_expiry/)
  assert.match(markup, /label\.persistent/)
})

test('the VM table renders one row per VM and an empty state', () => {
  const rows = renderToStaticMarkup(
    React.createElement(VmTable, {
      vms: [sandboxVm(), sandboxVm({ id: '112233445566', name: 'second' })],
      t,
      busy: '',
      now,
      onAct: () => {},
    }),
  )
  assert.equal((rows.match(/<tr/g) ?? []).length, 3) // header + 2 rows
  assert.match(rows, /112233445566/)

  const empty = renderToStaticMarkup(
    React.createElement(VmTable, { vms: [], t, busy: '', now, onAct: () => {} }),
  )
  assert.match(empty, /empty\.vms/)
})

test('the preset table formats sizes and shows the empty state', () => {
  const markup = renderToStaticMarkup(
    React.createElement(PresetTable, {
      t,
      presets: [
        {
          id: 'tools:base',
          title: 'Base image',
          summary: 'one line',
          os: 'windows',
          arch: 'x64',
          size_bytes: 2 * 1024 * 1024 * 1024,
          vm_refs: 3,
          tags: ['dev'],
        },
      ],
    }),
  )
  assert.match(markup, /tools:base/)
  assert.match(markup, /2\.0 GB/)
  assert.match(markup, />3</)
  assert.match(markup, /label\.id/)
  assert.match(markup, /label\.title/)
  assert.match(markup, /label\.tags/)

  const empty = renderToStaticMarkup(React.createElement(PresetTable, { t, presets: [] }))
  assert.match(empty, /empty\.presets/)
})

test('the backend tab reports capabilities, requirements and the backend list', () => {
  const markup = renderToStaticMarkup(
    React.createElement(BackendTab, {
      t,
      data: {
        backend: {
          id: 'mock',
          display_name: 'Mock',
          available: true,
          implemented: true,
          capabilities: { create: true, screenshot: 'full', input: 'full', sandbox_disks: true },
          required_privilege: { create: 'none', screenshot: 'none' },
        },
        token: { level: 'admin' },
        sandbox_only: false,
        backends: [{ id: 'hyperv', display_name: 'Hyper-V', available: false, implemented: false, modes: ['local'] }],
      },
    }),
  )
  assert.match(markup, /Mock/)
  assert.match(markup, /admin/)
  assert.match(markup, /screenshot/)
  assert.match(markup, /none/)
  assert.match(markup, /Hyper-V/)
  assert.match(markup, /note\.backend_hint/)
  assert.match(markup, /setup\.title/)
  assert.match(markup, /setup\.no_remote_note/)
  assert.match(markup, /setup\.save/)
})

test('the backend setup wizard renders PVE fields without echoing a token', () => {
  const markup = renderToStaticMarkup(
    React.createElement(BackendTab, {
      t,
      onRefresh: () => {},
      data: {
        backend: {
          id: 'pve',
          display_name: 'Proxmox VE',
          available: true,
          implemented: true,
          capabilities: { create: true, screenshot: 'full', input: 'full', remote_connect: true },
          required_privilege: { create: 'none', screenshot: 'none' },
        },
        token: { level: 'admin' },
        sandbox_only: false,
        backends: [
          {
            id: 'pve',
            display_name: 'Proxmox VE',
            available: true,
            implemented: true,
            active: true,
            modes: ['remote'],
            reason: '',
            capabilities: { create: true, screenshot: 'full', input: 'full', remote_connect: true, sandbox_disks: false },
          },
          {
            id: 'hyperv',
            display_name: 'Hyper-V',
            available: false,
            implemented: true,
            modes: ['local', 'remote'],
            reason: 'vmms is not running',
            capabilities: { create: true, screenshot: 'none', input: 'none', remote_connect: true, sandbox_disks: true },
          },
        ],
      },
    }),
  )
  assert.match(markup, /setup\.title/)
  assert.match(markup, /setup\.pve_note/)
  assert.match(markup, /setup\.token_hint/)
  assert.match(markup, /setup\.save/)
  assert.match(markup, /type="password"/)
  assert.match(markup, /id="dsvmb-setup-token"/)
  assert.match(markup, /type="checkbox"/)
  assert.match(markup, /setup\.import_storage/)
  for (const field of ['endpoint', 'node', 'storage', 'import-storage', 'bridge']) {
    assert.ok(markup.includes(`id="dsvmb-setup-${field}"`), `missing ${field} field`)
  }
  assert.match(markup, /vmms is not running/)
  assert.match(markup, /label\.active/)
  const tokenTag = markup.match(/<input[^>]*id="dsvmb-setup-token"[^>]*>/)
  assert.ok(tokenTag, 'token input must render')
  assert.doesNotMatch(tokenTag[0], /\svalue=/)
  assert.doesNotMatch(markup, /secret-token/)
})

test('optional endpoint backends render only their own fields', () => {
  const dataFor = (id, displayName, modes) => ({
    backend: {
      id,
      display_name: displayName,
      available: true,
      implemented: true,
      capabilities: { create: true, screenshot: 'full', input: 'full' },
      required_privilege: { create: 'none' },
    },
    token: { level: 'admin' },
    sandbox_only: false,
    backends: [
      {
        id,
        display_name: displayName,
        available: true,
        implemented: true,
        active: true,
        modes,
        reason: '',
        capabilities: { create: true, screenshot: 'full', input: 'full' },
      },
    ],
  })

  const hyperv = renderToStaticMarkup(
    React.createElement(BackendTab, { t, data: dataFor('hyperv', 'Hyper-V', ['local', 'remote']) }),
  )
  assert.match(hyperv, /setup\.hyperv_note/)
  assert.match(hyperv, /id="dsvmb-setup-endpoint"/)
  assert.doesNotMatch(hyperv, /id="dsvmb-setup-token"/)
  assert.doesNotMatch(hyperv, /type="password"/)

  const qemu = renderToStaticMarkup(
    React.createElement(BackendTab, { t, data: dataFor('qemu', 'QEMU (VNC)', ['local']) }),
  )
  assert.match(qemu, /setup\.local_note/)
  assert.match(qemu, /id="dsvmb-setup-endpoint"/)
  assert.doesNotMatch(qemu, /type="password"/)

  const mock = renderToStaticMarkup(
    React.createElement(BackendTab, { t, data: dataFor('mock', 'Mock', ['local']) }),
  )
  assert.match(mock, /setup\.no_remote_note/)
  assert.doesNotMatch(mock, /id="dsvmb-setup-endpoint"/)
})

test('client zh and en dictionaries keep the same keys', () => {
  assert.deepEqual(Object.keys(dictionaries.zh).sort(), Object.keys(dictionaries.en).sort())
  for (const dictionary of [dictionaries.zh, dictionaries.en]) {
    assert.match(dictionary['note.backend_hint'], /vmbridge setup --backend/)
    assert.ok(dictionary['note.pointer_hint'].length > 10)
    for (const key of [
      'setup.title',
      'setup.select',
      'setup.fields',
      'setup.endpoint',
      'setup.token',
      'setup.token_hint',
      'setup.node',
      'setup.storage',
      'setup.import_storage',
      'setup.import_storage_hint',
      'setup.bridge',
      'setup.insecure',
      'setup.save',
      'setup.saved',
      'setup.failed',
    ]) {
      assert.equal(typeof dictionary[key], 'string', `${key} must exist`)
      assert.ok(dictionary[key].length > 0)
    }
    for (const key of [
      'label.title',
      'label.tags',
      'label.vm',
      'label.all_vms',
      'label.remaining_inline',
      'cap.create',
      'cap.configure',
      'cap.snapshot',
      'cap.remote_connect',
      'cap.screen',
      'cap.input',
      'cap.preset_clone',
    ]) {
      assert.equal(typeof dictionary[key], 'string', `${key} must exist`)
      assert.ok(dictionary[key].length > 0)
    }
  }
})

test('the grants and audit tabs render rows and empty states', () => {
  const grants = renderToStaticMarkup(
    React.createElement(GrantsTab, {
      t,
      grants: [
        {
          id: 'g1',
          owner_session: 'session-a',
          grantee_session: 'session-b',
          vm_id: null,
          until: null,
          expired: false,
        },
      ],
    }),
  )
  assert.match(grants, /session-a/)
  assert.match(grants, /session-b/)
  assert.match(grants, /label\.all_vms/)

  const audit = renderToStaticMarkup(
    React.createElement(AuditTab, {
      t,
      records: [
        { id: 1, ts: '2026-12-14T10:00:00Z', op: 'vm.create', session: 's', purpose: 'create it', vm_id: 'v1' },
      ],
    }),
  )
  assert.match(audit, /vm\.create/)
  assert.match(audit, /create it/)
  assert.match(audit, /label\.vm/)

  assert.match(
    renderToStaticMarkup(React.createElement(GrantsTab, { t, grants: [] })),
    /empty\.grants/,
  )
  assert.match(
    renderToStaticMarkup(React.createElement(AuditTab, { t, records: [] })),
    /empty\.audit/,
  )
})

test('the panel renders its shell with all six tabs', () => {
  const markup = renderToStaticMarkup(React.createElement(VmsPanel, { t, sessionId: 'session-a' }))
  assert.match(markup, /dsvmb_panel/)
  assert.match(markup, /panel\.title/)
  for (const tab of TABS) {
    assert.ok(markup.includes(`tab.${tab}`), `missing tab ${tab}`)
  }
  // The panel starts by loading, not by showing a crash or empty table.
  assert.match(markup, /loading/)
})

test('guestPointFromPointer maps letterboxed preview clicks back to guest pixels', () => {
  const image = { width: 1600, height: 1200 }
  assert.deepEqual(
    guestPointFromPointer(200, 150, { left: 0, top: 0, width: 400, height: 300 }, image),
    { x: 800, y: 600 },
  )
  const wide = { left: 0, top: 0, width: 800, height: 300 }
  assert.equal(guestPointFromPointer(0, 150, wide, image), null)
  assert.equal(guestPointFromPointer(800, 150, wide, image), null)
  assert.deepEqual(guestPointFromPointer(200, 150, wide, image), { x: 0, y: 600 })
  assert.deepEqual(guestPointFromPointer(600, 150, wide, image), { x: 1599, y: 600 })
  const tall = { left: 10, top: 20, width: 300, height: 600 }
  assert.equal(guestPointFromPointer(160, 100, tall, image), null)
  assert.deepEqual(guestPointFromPointer(160, 320, tall, image), { x: 800, y: 600 })
})

test('session helpers scope machines to the session and localize backend names', () => {
  const data = sessionData()
  const scoped = sessionMachines(data, 'session-a')
  assert.equal(scoped.length, 1)
  assert.equal(scoped[0].name, 'sandbox-demo')
  const fallback = sessionMachines({ ...data, session_vms: undefined }, 'session-a')
  assert.deepEqual(fallback.map(vm => vm.id), ['aabbccddeeff'])
  assert.equal(vmCapabilities(scoped[0], data.backends).screenshot, 'full')
  assert.equal(backendName('mock', data.backends, zhT), 'Mock（仅用于测试）')
  assert.equal(backendName('hyperv', data.backends, zhT), 'Hyper-V')
  assert.equal(backendName('custom', [{ id: 'custom', display_name: 'Custom remote' }], zhT), 'Custom remote')
  assert.equal(backendSourceLabel('session', zhT), '仅本会话')
  assert.equal(backendSourceLabel('global', zhT), '全局默认')
  assert.equal(backendSourceLabel('default', zhT), '内置默认')
})

test('the top session view renders the live screen, controls and input composer', () => {
  const data = sessionData()
  const snapshot = snapshotFor(data)
  const markup = renderToStaticMarkup(React.createElement(SessionVmDashboard, {
    t: zhT,
    sessionId: 'session-a',
    vmStore: storeWithSnapshot(snapshot),
    snapshot,
  }))
  assert.match(markup, /dsvmb_svRoot/)
  assert.match(markup, /虚拟机画面/)
  assert.match(markup, /sandbox-demo/)
  assert.doesNotMatch(markup, /other-vm/)
  assert.match(markup, /\/vm-bridge\/screenshot\?vm=aabbccddeeff/)
  assert.match(markup, /实时画面/)
  assert.match(markup, /暂停/)
  assert.match(markup, /停止/)
  assert.match(markup, /关机/)
  assert.match(markup, /发送文字到虚拟机/)
  assert.match(markup, /点击画面发送左键/)
  assert.match(markup, /aria-label="当前会话后端"/)
  assert.match(markup, /value="mock"/)
  assert.doesNotMatch(markup, /跟随全局默认/)

  const overridden = sessionData({ backend_source: 'session', session_backend: 'mock' })
  const overriddenMarkup = renderToStaticMarkup(React.createElement(SessionVmDashboard, {
    t: zhT,
    sessionId: 'session-a',
    vmStore: storeWithSnapshot(snapshotFor(overridden)),
    snapshot: snapshotFor(overridden),
  }))
  assert.match(overriddenMarkup, /仅本会话/)
  assert.match(overriddenMarkup, /跟随全局默认/)
})

test('the top session view has a purposeful empty state', () => {
  const data = sessionData({ session_vms: [] })
  const snapshot = snapshotFor(data)
  const markup = renderToStaticMarkup(React.createElement(SessionVmDashboard, {
    t: zhT, sessionId: 'session-a', vmStore: storeWithSnapshot(snapshot), snapshot,
  }))
  assert.match(markup, /dsvmb_svEmpty/)
  assert.match(markup, /这个会话还没有虚拟机/)
  assert.match(markup, /当前会话后端/)
  assert.doesNotMatch(markup, /<img/)
})

test('the right sidebar status panel renders backend, counts and live preview', () => {
  const data = sessionData()
  const snapshot = snapshotFor(data)
  const markup = renderToStaticMarkup(React.createElement(VmSidebarPanel, {
    t: zhT, sessionId: 'session-a', vmStore: storeWithSnapshot(snapshot), snapshot,
  }))
  assert.match(markup, /dsvmb_side/)
  assert.match(markup, /虚拟机状态/)
  assert.match(markup, /aria-label="当前会话后端"/)
  assert.match(markup, /<span[^>]*>1<\/span>/)
  assert.match(markup, /运行中/)
  assert.match(markup, /sandbox-demo/)
  assert.match(markup, /dsvmb_sidePreview/)
  assert.match(markup, /\/vm-bridge\/screenshot\?vm=aabbccddeeff/)
  assert.match(markup, /暂停/)
  assert.match(markup, /停止/)
})

test('header button and environment rows render compact live monitors', () => {
  const data = sessionData()
  const snapshot = snapshotFor(data)
  const store = storeWithSnapshot(snapshot)
  const header = renderToStaticMarkup(React.createElement(VmHeaderButton, {
    t: zhT, sessionId: 'session-a', vmStore: store, onOpen: () => {},
  }))
  assert.match(header, /dsvmb_hdrBtn/)
  assert.match(header, /1\/1/)
  assert.match(header, /当前会话的虚拟机 · 1\/1/)

  const rows = ['machines', 'running', 'backend'].map(kind => renderToStaticMarkup(
    React.createElement(VmEnvRow, {
      t: zhT,
      sessionId: 'session-a',
      vmStore: store,
      kind,
      onOpen: () => {},
      dismissOverlay: () => {},
    }),
  )).join('')
  assert.equal((rows.match(/data-session-panel-row=""/g) ?? []).length, 3)
  assert.match(rows, /data-vm-bridge-row="machines"/)
  assert.match(rows, /data-vm-bridge-row="running"/)
  assert.match(rows, /data-vm-bridge-row="backend"/)
  assert.match(rows, /data-row-part="icon"/)
  assert.match(rows, /data-row-part="content"/)
  assert.match(rows, /虚拟机/)
  assert.match(rows, /运行中的虚拟机/)
  assert.match(rows, /当前会话后端/)
  assert.match(rows, /Mock（仅用于测试）/)
  assert.equal((rows.match(/>1<\/span>/g) ?? []).length, 2)
})

test('session GUIs distinguish first-load failure from an empty session and expose retry', () => {
  const failure = snapshotFor(null, { error: 'network down' })
  const store = storeWithSnapshot(failure)
  const main = renderToStaticMarkup(React.createElement(SessionVmDashboard, {
    t: zhT, sessionId: 'session-a', vmStore: store, snapshot: failure,
  }))
  assert.match(main, /加载失败/)
  assert.match(main, /network down/)
  assert.match(main, />重试<\/button>/)
  assert.doesNotMatch(main, /这个会话还没有虚拟机/)

  const side = renderToStaticMarkup(React.createElement(VmSidebarPanel, {
    t: zhT, sessionId: 'session-a', vmStore: store, snapshot: failure,
  }))
  assert.match(side, /加载失败/)
  assert.match(side, /network down/)
  assert.match(side, />重试<\/button>/)
  assert.doesNotMatch(side, /当前会话还没有虚拟机/)

  const header = renderToStaticMarkup(React.createElement(VmHeaderButton, {
    t: zhT, sessionId: 'session-a', vmStore: store, onOpen: () => {},
  }))
  assert.match(header, /data-error="true"/)
  assert.match(header, />!<\/span>/)
  assert.match(header, /加载失败: network down/)

  const rows = renderToStaticMarkup(React.createElement(VmEnvRow, {
    t: zhT, sessionId: 'session-a', vmStore: store, kind: 'machines', onOpen: () => {}, dismissOverlay: () => {},
  }))
  assert.match(rows, /data-error="true"/)
  assert.match(rows, />!<\/span>/)
  assert.match(rows, /加载失败: network down/)
})

test('the session store shares selection between the big view and sidebar', () => {
  const store = createVmStore()
  const seen = []
  const stop = store.subscribe('', () => seen.push(store.getSnapshot('').selectedVmId))
  assert.equal(store.getSnapshot('').selectedVmId, null)
  store.selectVm('', 'vm-b')
  assert.deepEqual(seen, ['vm-b'])
  assert.equal(store.getSnapshot('').selectedVmId, 'vm-b')
  store.selectVm('', 'vm-b')
  assert.equal(seen.length, 1)
  stop()
})

test('client apply registers all session GUI seats through the optional right Sidebar services', () => {
  const registered = []
  const injected = []
  const tabTypes = []
  const openedTabs = []
  let inspectProvider = null

  const slots = {
    inject(owner, callback) {
      injected.push(owner)
      return callback()
    },
    register(options, component) {
      registered.push({ options, component })
      return () => {}
    },
    entries(slotName) {
      return registered
        .filter(entry => entry.options.name === slotName)
        .map(entry => ({ options: entry.options }))
    },
  }

  const makeScope = () => ({
    effect(fn) {
      fn()
      return () => {}
    },
    slots,
    locale: {
      register: () => () => {},
      bind: () => zhT,
    },
    sidebarRightTabs: {
      register(definition) {
        tabTypes.push(definition)
        return () => {}
      },
    },
    sidebarRight: {
      openTab(kind) {
        openedTabs.push(kind)
      },
    },
    cordisInspect: {
      register(definition) {
        inspectProvider = definition
        return () => {}
      },
    },
    get(name) {
      return name === 'slots' ? slots : undefined
    },
  })

  const rootScope = makeScope()
  const root = {
    effect: rootScope.effect,
    slots,
    locale: rootScope.locale,
    get: rootScope.get,
    inject(dependencies, callback) {
      injected.push(...dependencies)
      callback(makeScope())
    },
  }
  client.apply(root)

  const bySlot = name => registered.filter(entry => entry.options.name === name)
  const view = bySlot('conversation.view')
  assert.equal(view.length, 1)
  assert.equal(view[0].options.id, SESSION_VIEW_ID)
  assert.equal(view[0].options.order, 20)
  assert.equal(view[0].options.label(), '虚拟机')
  assert.equal(view[0].component, SessionVmView)

  const right = bySlot('sidebar.right.pane.tab')
  assert.equal(right.length, 1)
  assert.equal(right[0].options.key, RIGHT_TAB_ID)
  assert.equal(right[0].component, VmSidebarTab)
  assert.equal(tabTypes.length, 1)
  assert.equal(tabTypes[0].id, RIGHT_TAB_ID)
  assert.equal(tabTypes[0].kind, RIGHT_TAB_KIND)
  assert.equal(tabTypes[0].priority, 'extension')
  assert.equal(tabTypes[0].title(), '虚拟机状态')
  assert.equal(tabTypes[0].guide.length, 1)
  assert.equal(tabTypes[0].guide[0].id, RIGHT_TAB_KIND)
  assert.equal(tabTypes[0].guide[0].order, 80)
  assert.equal(tabTypes[0].guide[0].icon, VmMark)

  const header = bySlot('conversation.session.header.utilities')
  assert.equal(header.length, 1)
  assert.equal(header[0].options.id, 'vm-bridge-open')
  assert.equal(header[0].options.order, 33)
  assert.equal(header[0].component, VmHeaderButton)
  header[0].options.inject().onOpen()
  assert.deepEqual(openedTabs, [RIGHT_TAB_KIND])

  const env = bySlot('conversation.session.panel.environment.row')
  assert.deepEqual(env.map(entry => entry.options.order), [50, 51, 52])
  assert.deepEqual(env.map(entry => entry.options.id), Object.values(ENV_ROW_IDS))
  assert.deepEqual(env.map(entry => entry.options.inject().kind), ['machines', 'running', 'backend'])
  assert.ok(env.every(entry => entry.component === VmEnvRow))
  assert.ok(injected.includes('sidebarRightTabs'))
  assert.ok(injected.includes('sidebarRight'))

  assert.ok(inspectProvider)
  const status = inspectProvider.query('status')
  assert.equal(status.active, true)
  assert.equal(status.conversationViewId, SESSION_VIEW_ID)
  assert.equal(status.rightTabId, RIGHT_TAB_ID)
  assert.equal(status.rightTabKind, RIGHT_TAB_KIND)
  assert.equal(status.seats.conversationViewSeated, true)
  assert.equal(status.seats.rightTabSeated, true)
  assert.equal(status.seats.headerUtilitySeated, true)
  assert.equal(status.seats.environmentRowsSeated, true)
  assert.ok(status.routes.includes('/vm-bridge/backend/use'))
})

test('time and size formatters keep a stable placeholder', () => {
  assert.equal(formatSeconds(undefined), '---')
  assert.equal(formatSeconds(0), '0s')
  assert.equal(formatSeconds(59), '59s')
  assert.equal(formatSeconds(61), '1m 01s')
  assert.equal(formatSeconds(3700), '1h 01m')
  assert.equal(formatBytes(undefined), '---')
  assert.equal(formatBytes(0), '---')
  assert.equal(formatBytes(2048), '2.0 KB')
  assert.equal(formatBytes(1024 * 1024 * 1024), '1.0 GB')
})
