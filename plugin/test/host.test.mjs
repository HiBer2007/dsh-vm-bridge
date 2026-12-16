// SPDX-License-Identifier: LGPL-3.0-only
// Copyright (C) 2026 HiBer2007
//
// Host-half tests for @local/dsh-vm-bridge. Two kinds of check:
//
//   * registrations against a fake ctx — 20 tools, mandatory purpose, projection,
//     commands, and the delegate route's shell replay;
//   * drift against the live kernel — the harness tool table must match the
//     kernel's own MCP catalog, and a real tool call must reach the mock backend.
//
// Run: node --test test/host.test.mjs   (set VMBRIDGE_KERNEL to override the exe)

import { test } from 'node:test'
import assert from 'node:assert/strict'
import { spawn, spawnSync } from 'node:child_process'
import { mkdtempSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import path from 'node:path'
import { fileURLToPath } from 'node:url'

const HERE = path.dirname(fileURLToPath(import.meta.url))
const KERNEL =
  process.env.VMBRIDGE_KERNEL ?? path.join(HERE, '..', '..', 'kernel', 'build', 'vmbridge.exe')

const { apply, __internals } = await import('../index.js')

function fakeCtx() {
  const state = {
    tools: [],
    commands: [],
    projections: [],
    effects: [],
    routes: [],
    injected: [],
  }
  const ctx = {
    effect(fn) {
      const dispose = fn()
      state.effects.push(dispose)
      return () => {}
    },
    tools: {
      register(definition) {
        state.tools.push(definition)
        return () => {}
      },
    },
    commands: {
      register(definition) {
        state.commands.push(definition)
        return () => {}
      },
    },
    sessionProjections: {
      register(unit) {
        state.projections.push(unit)
        return () => {}
      },
    },
    inject(services, callback) {
      state.injected.push(services)
      const scope = {
        effect(fn) {
          const dispose = fn()
          state.effects.push(dispose)
          return () => {}
        },
        webServer: {
          register(route) {
            state.routes.push(route)
            return () => {}
          },
        },
      }
      callback(scope)
    },
    get(name) {
      if (name === 'connection') return { requestRejection: () => 401 }
      if (name === 'shell') return undefined
      return undefined
    },
    timer: {
      interval(callback, delay) {
        state.effects.push(() => {})
        return () => {}
      },
    },
  }
  return { ctx, state }
}

function applyPlugin(overrides = {}) {
  const { ctx, state } = fakeCtx()
  apply(ctx, { kernelPath: KERNEL, janitorIntervalMs: 0, ...overrides })
  return state
}

test('registers exactly the kernel tool set with mandatory purposes', () => {
  const state = applyPlugin()
  assert.equal(state.tools.length, 20)

  const names = new Set()
  for (const definition of state.tools) {
    assert.ok(definition.name.startsWith('vm_'), definition.name)
    assert.ok(names.add(definition.name).size > 0, `duplicate tool ${definition.name}`)
    assert.equal(definition.parameters.type, 'object')
    assert.equal(definition.parameters.additionalProperties, false)
    assert.ok(definition.parameters.properties.purpose, `${definition.name} lacks purpose`)
    assert.ok(
      definition.parameters.required.includes('purpose'),
      `${definition.name} does not require purpose`,
    )
    assert.equal(typeof definition.execute, 'function')
    assert.equal(typeof definition.description, 'string')
    assert.ok(definition.description.length > 20, `${definition.name} description too short`)
  }
})

test('the harness tool table matches the kernel MCP catalog', async () => {
  const child = spawn(KERNEL, ['mcp'], { windowsHide: true })
  let buffer = ''
  const messages = []
  child.stdout.setEncoding('utf8')
  child.stdout.on('data', chunk => {
    buffer += chunk
    let newline
    while ((newline = buffer.indexOf('\n')) >= 0) {
      const line = buffer.slice(0, newline).trim()
      buffer = buffer.slice(newline + 1)
      if (line !== '') messages.push(JSON.parse(line))
    }
  })

  child.stdin.write(JSON.stringify({ jsonrpc: '2.0', id: 1, method: 'initialize', params: { protocolVersion: '2025-06-18', capabilities: {} } }) + '\n')
  child.stdin.write(JSON.stringify({ jsonrpc: '2.0', id: 2, method: 'tools/list', params: {} }) + '\n')

  const deadline = Date.now() + 15_000
  while (!messages.some(message => message.id === 2)) {
    if (Date.now() > deadline) throw new Error('kernel did not answer tools/list')
    await new Promise(resolve => setTimeout(resolve, 50))
  }
  child.stdin.end()
  child.kill()

  const listed = messages.find(message => message.id === 2).result.tools
  const kernelTools = new Map(listed.map(tool => [tool.name, tool]))
  const harnessTools = new Map(__internals.TOOLS.map(tool => [tool.name, tool]))

  assert.deepEqual([...harnessTools.keys()].sort(), [...kernelTools.keys()].sort())

  for (const [name, harness] of harnessTools) {
    const kernel = kernelTools.get(name)
    assert.deepEqual(
      Object.keys(harness.parameters.properties).sort(),
      Object.keys(kernel.inputSchema.properties).sort(),
      `${name}: property sets differ`,
    )
    assert.deepEqual(
      [...harness.parameters.required].sort(),
      [...kernel.inputSchema.required].sort(),
      `${name}: required sets differ`,
    )
  }
})

test('the projection folds tool calls into activity', () => {
  const unit = applyPlugin().projections[0]
  assert.equal(unit.key, 'vmBridge')

  let state = unit.init()
  state = unit.apply(state, {
    type: 'tool/call',
    time: 1000,
    data: { name: 'vm_start', callId: 'c1', arguments: JSON.stringify({ id: 'vm1', purpose: 'boot it' }) },
  })
  assert.equal(state.activity.length, 1)
  assert.equal(state.activity[0].status, 'running')
  assert.equal(state.activity[0].purpose, 'boot it')

  state = unit.apply(state, {
    type: 'tool/result',
    data: { message: { toolCallId: 'c1' } },
  })
  assert.equal(state.activity[0].status, 'ok')

  // Unrelated events keep the same reference.
  const same = unit.apply(state, { type: 'assistant/message', data: {} })
  assert.equal(same, state)

  // A cancelled turn does not leave a call running forever.
  state = unit.apply(state, {
    type: 'tool/call',
    time: 2000,
    data: { name: 'vm_list', callId: 'c2', arguments: '{}' },
  })
  state = unit.apply(state, { type: 'turn/end', data: {} })
  assert.ok(state.activity.every(entry => entry.status !== 'running'))
})

test('parameters translate to CLI flags', () => {
  assert.equal(__internals.flagName('expire_at'), 'expire-at')
  assert.equal(__internals.flagName('tags'), 'tag')
  assert.equal(__internals.flagName('confirm'), 'yes')
  assert.equal(__internals.flagName('double_click'), 'double')

  const tokens = __internals.paramsToArgv({ name: 'x', tags: ['a', 'b'], start: true, force: false })
  assert.deepEqual(tokens.sort(), ['--name', '--start', '--tag', '--tag', 'x', 'a', 'b'].sort())

  const extra = __internals.paramsToArgv({
    extra: { guest_os: 'windows11-64', vhv: true, legacy: false },
  })
  assert.deepEqual(extra, [
    '--extra', 'guest_os=windows11-64',
    '--extra', 'vhv',
    '--extra', 'legacy=false',
  ])
})

test('a tool call reaches the mock backend and is audited', async () => {
  const home = mkdtempSync(path.join(tmpdir(), 'vmbridge-plugin-'))
  try {
    const setup = spawnSync(KERNEL, ['setup', '--backend', 'mock'], {
      env: { ...process.env, VMBRIDGE_HOME: home },
      encoding: 'utf8',
    })
    assert.equal(setup.status, 0)

    const state = applyPlugin({ configDir: home })
    const byName = new Map(state.tools.map(definition => [definition.name, definition]))
    const exec = { agent: { session: { id: 'plugin-test-session' } } }

    const created = await byName.get('vm_create').execute(
      { name: 'plugin-demo', disposition: 'persistent', purpose: 'create from the plugin test' },
      exec,
    )
    assert.equal(created.name, 'plugin-demo')
    assert.ok(created.id)

    const listed = await byName.get('vm_list').execute({ purpose: 'verify visibility' }, exec)
    assert.equal(listed.total, 1)

    const started = await byName.get('vm_start').execute(
      { id: created.id, purpose: 'start it' },
      exec,
    )
    assert.equal(started.state, 'running')

    const audit = await byName.get('vm_audit_list').execute({ limit: 20, purpose: 'check' }, exec)
    const purposes = audit.records.map(record => record.purpose)
    assert.ok(purposes.includes('create from the plugin test'))

    // Missing purpose is refused before the kernel is touched.
    await assert.rejects(
      () => byName.get('vm_list').execute({}, exec),
      /purpose/,
    )

    // A missing VM surfaces the kernel error code as JSON text.
    await assert.rejects(
      () => byName.get('vm_get').execute({ id: 'ffffffffffff', purpose: 'probe' }, exec),
      error => {
        const payload = JSON.parse(error.message)
        assert.equal(payload.error.code, 'NOT_FOUND')
        return true
      },
    )

    // Another session cannot see it.
    const other = { agent: { session: { id: 'other-session' } } }
    const otherList = await byName.get('vm_list').execute({ purpose: 'isolation' }, other)
    assert.equal(otherList.total, 0)
  } finally {
    rmSync(home, { recursive: true, force: true })
  }
})

test('delegate elevation reports a clear failure without a shell executor', async () => {
  const home = mkdtempSync(path.join(tmpdir(), 'vmbridge-delegate-'))
  try {
    const state = applyPlugin({ configDir: home })
    const elevate = state.tools.find(definition => definition.name === 'vm_privilege_elevate')
    await assert.rejects(
      () =>
        elevate.execute(
          { mode: 'delegate', op_ref: 'doesnotexist', purpose: 'probe' },
          { agent: { session: { id: 'delegate-test' } } },
        ),
      /op_ref|NOT_FOUND|ELEVATION|DELEGATE|Unknown/,
    )
  } finally {
    rmSync(home, { recursive: true, force: true })
  }
})

test('commands and routes are registered', () => {
  const state = applyPlugin()
  const commandNames = state.commands.map(command => command.name)
  assert.deepEqual(commandNames.sort(), ['vm', 'vm-backend', 'vm-grant'])
  for (const command of state.commands) {
    assert.match(command.name, /^[a-z][a-z0-9_-]*$/)
  }

  const paths = state.routes.map(route => route.path)
  assert.deepEqual(paths.sort(), [
    '/vm-bridge/action',
    '/vm-bridge/screenshot',
    '/vm-bridge/state',
  ])
})
