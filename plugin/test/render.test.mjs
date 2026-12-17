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
  pointerOverlayPosition,
  capabilityValueText,
  backendCapabilitySummary,
  formatSeconds,
  formatBytes,
  TABS,
  PANEL_ID,
  dictionaries,
} = client.__internals

const t = key => key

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
